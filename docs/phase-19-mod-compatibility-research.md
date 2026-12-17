# Phase 19 Research: Third-Party Mod & Ecosystem Compatibility

**Date:** 2026-12-18 (audited against `master` `867fa8f`)  
**Baseline:** `master` (`867fa8f`, EDPE `v0.9.0` / Elite Dangerous 4.5+ build 337764, 3-layer `UiLayer`, Phases 13–15 Frame Generation verified, Phase 16 FSR 4.1.2 / DittoSR / XeSS, Phase 17 Low Latency `17.1`–`17.5` researched on `feat/phase-17` — not yet merged to `master`)  
**Scope:** Phase 19 ([PLAN.md](../PLAN.md#phase-19--third-party-mod--ecosystem-compatibility), [README.md](../README.md#roadmap), [roadmap-research-overview.md](roadmap-research-overview.md), [elite_dangerous_optimization_roadmap.md](elite_dangerous_optimization_roadmap.md#vis-04-hash-resilient-structural-hud-detection-edhm--3dmigoto-coexistence-phase-19), [phase-17-low-latency-framework-research.md](phase-17-low-latency-framework-research.md), [linux-proton-and-renderdoc-research.md](linux-proton-and-renderdoc-research.md), [runtime-subsystems-and-config.md](runtime-subsystems-and-config.md))  
**Target Ecosystem:** **EDHM-UI / 3Dmigoto**, **ReShade (v5.x / v6.x, Non-Addon & Add-on)**, **Special K**, **RTSS (RivaTuner)**, **Steam / Discord / NVIDIA App / AMD Adrenalin Overlays**, **Linux / Proton / SteamOS (DXVK, vkd3d-proton, MangoHud, vkBasalt, Gamescope)**  
**Status:** `IMPLEMENTED (19.1–19.4 on feat/phase-19; pending live Windows/Proton validation)` — Core proxy hardening (`src/system_dll.h`, `src/dxgi_proxy.cpp`, `src/d3d11_proxy.cpp`), runtime module/Proton scanner & `nvapi64.dll` isolation (`src/mod_compat_logic.h`, `src/mod_compat.h/.cpp`), unified HUD classifier + `ContextShadowState` `depthWriteZero` + EDHM Tier-1 / `VIS-04` structural matcher + custom `[HUD]` shader allowlists (`src/edhm_hud_compat.h`, `src/context_state_shadow.h`, `src/ui_layer.cpp`, `src/context_census.cpp`), read-only `d3dx.ini` diagnostics, `F5` Mod Ecosystem / EDHM UI (`src/ui.cpp`), and `--- Mod Ecosystem ---` log parsing (`.github/scripts/parse_issue_logs.py`) are implemented with unit tests (`tests/proxy_chaining_test.cpp`, `tests/edhm_hud_compat_test.cpp`, `tests/context_state_shadow_test.cpp`, `.github/scripts/test_parse_issue_logs.py`). Future `P2` ReShade v6 `.addon64` FG bridge remains deferred.

**Provenance Tags Used in This Document:**
- `VERIFIED` — Confirmed directly in EDPE `HEAD` (`867fa8f`) source code or official Win32 / DXGI / D3D11 / D3D12 specifications.
- `REFERENCE-CODE` — Confirmed against public architectures of third-party projects (`bo3b/3Dmigoto`, `BlueMystical/EDHM_UI`, `crosire/reshade`, `SpecialKO/SpecialK`, `optiscaler/OptiScaler`, `doitsujin/dxvk`, `DadSchoorse/vkBasalt`); no GPL code is copied into EDPE.
- `EXPERIMENTAL` / `HYPOTHESIS` — Proposed designs or runtime interactions requiring live in-game, PIX/RenderDoc, or multi-mod stack verification before production promotion.

---

## 1. Ecosystem Conflict Map & `HEAD` Architectural Audit (`VERIFIED` + `REFERENCE-CODE`)

Elite Dangerous players frequently stack multiple graphics injectors in the `EliteDangerous64.exe` directory. Direct inspection of EDPE `HEAD` (`867fa8f`) confirms strong baseline safety (`DllMain` in [`src/dllmain.cpp`](../src/dllmain.cpp#L11-L32) performs zero `LoadLibrary*` calls; `LoadSystemDll` / `LoadChainedOrSystemDll` in [`src/system_dll.h`](../src/system_dll.h#L9-L61) enforce `HMODULE` self-load protection and fail-open fallback to `System32`), **but reveals four concrete architectural gaps in `HEAD`**:

1. **Hidden `d3d11.dll` Bypass of EDHM / 3Dmigoto (`VERIFIED`):** `syncConfigOnce()` ([`src/dxgi_proxy.cpp`](../src/dxgi_proxy.cpp#L60-L92)) calls `edpe::installD3D11Hooks()` ([`src/d3d11_proxy.cpp`](../src/d3d11_proxy.cpp#L545-L605)), which patches `EliteDangerous64.exe`'s IAT for `d3d11.dll!D3D11CreateDevice` and `D3D11CreateDeviceAndSwapChain` to `EdpeD3D11CreateDevice` / `EdpeD3D11CreateDeviceAndSwapChain`. Although `installD3D11Hooks()` saves the original IAT pointers in function-local `static void* s_orig_d3d11` / `s_orig_d3d11_sc` (`L558-L566`), both `EdpeD3D11CreateDevice` ([`src/d3d11_proxy.cpp`](../src/d3d11_proxy.cpp#L641)) and `EdpeD3D11CreateDeviceAndSwapChain` ([`src/d3d11_proxy.cpp`](../src/d3d11_proxy.cpp#L697)) ignore them (promoting them to file-scope atomics is required) and unconditionally call `resolveRealSystemD3D11()` ([`src/d3d11_proxy.cpp`](../src/d3d11_proxy.cpp#L177-L193) → `chooseSystemD3D11()` in [`src/vtable_hook.h`](../src/vtable_hook.h#L45-L72)). Whenever Cobra calls `CreateDXGIFactory*` before `D3D11CreateDevice`, EDPE **silently bypasses a local `d3d11.dll` (EDHM / 3Dmigoto)** so EDHM never wraps the game device.
2. **Frame Generation (`D3D12ProxyPresenter`) Bypasses `[Proxy] ChainDxgiDll` (`VERIFIED`):** When FSR FG or DLSS-G is active, `observedPresent()` ([`src/dxgi_observer.cpp`](../src/dxgi_observer.cpp#L306-L310)) skips `original(swap_chain, sync_interval, flags)` on the game's D3D11 swapchain and instead presents via `D3D12ProxyPresenter` ([`src/d3d12_presenter.cpp`](../src/d3d12_presenter.cpp#L87-L185)) on a transparent child overlay window (`EDPE_FgOverlay`, [`src/fg_integration.cpp`](../src/fg_integration.cpp#L314-L410)) created directly through `LoadSystemDll(L"dxgi.dll")` (`L116`). Consequently, a ReShade DLL chained via `[Proxy] ChainDxgiDll` hooks only the hidden D3D11 swapchain and never sees the visible D3D12 FG output.
3. **DXGI Re-Entrancy Loop & Pre-Load Self-Chain Gap (`VERIFIED`):** In [`src/dxgi_proxy.cpp`](../src/dxgi_proxy.cpp#L94-L167), when `t_dxgiFactoryDepth > 0` (re-entrant call from a chained wrapper or RenderDoc), `EdpeCreateDXGIFactory*` still calls `resolveBackendDxgi()` instead of `LoadSystemDll(L"dxgi.dll")`, which would recurse infinitely if a chained `dxgi` wrapper re-enters EDPE. Additionally, `LoadChainedOrSystemDll()` ([`src/system_dll.h`](../src/system_dll.h#L28-L61)) checks `mod == selfMod` only *after* `LoadLibraryExW`, missing copied/hardlinked/symlinked self-chain loops before `DllMain` runs.
4. **Shadow State & Log Parser Gaps (`VERIFIED`):** `ContextShadowState` ([`src/context_state_shadow.h`](../src/context_state_shadow.h#L14-L61)) currently shadows `vs` and `stencilRef` but does **not** yet shadow `DepthWriteMask` (`depthWriteZero`), and [`.github/scripts/parse_issue_logs.py`](../.github/scripts/parse_issue_logs.py#L178-L219) parses only the session banner and `--- GPU & Driver ---` in `edpe.log` (not `--- Mod Ecosystem ---`).

| Tool / Overlay | Default Filename / Injection Method | Impact in `No-FG` (D3D11 + Phase 17) | Impact in `FG` (`D3D12ProxyPresenter`) | Linux / Proton Impact | Provenance |
|:---|:---|:---|:---|:---|:---|
| **EDHM-UI (`3Dmigoto`)** | `d3d11.dll` (+ `d3dcompiler_47.dll`, optional `nvapi64.dll`) | **CRITICAL:** (1) `installD3D11Hooks()` bypasses local `d3d11.dll` via `resolveRealSystemD3D11()`; (2) when active, `ShaderFixes/` PS overrides break the **28 exact `(vsHash, psHash)` pairs** in `context_census.cpp` / `ui_layer.cpp`; (3) local `nvapi64.dll` wrapper can collide with Phase 17.3 NVAPI Reflex. | Same HUD miss causes ghosted cockpit HUD inside FSR FG / DLSS-G optical flow & `FgUiPackPass`. | Needs `WINEDLLOVERRIDES="dxgi,d3d11=n,b"` and cooperative `d3d11` forwarding to DXVK `system32\d3d11.dll`. | `VERIFIED` + `REFERENCE-CODE` |
| **ReShade (v5/v6, Non-Addon & Add-on)** | `dxgi.dll` (collides with EDPE) or `d3d11.dll` | **HIGH:** Requires renaming to `ReShade64.dll` / `dxgi_reshade.dll` + `[Proxy] ChainDxgiDll` + `RESHADE_DISABLE_LOADING_CHECK=1`. `Generic Depth` must handle `<SSAAMultiplier> < 1.0` render-res `DSV #2`. | **CRITICAL:** `D3D12ProxyPresenter` bypasses `ChainDxgiDll` and skips D3D11 `Present`, leaving chained ReShade invisible/inactive during FG unless an Add-on or post-upscale hook is used. | Works via `ChainDxgiDll` in No-FG (`WINEDLLOVERRIDES="dxgi=n,b"`), but **vkBasalt** is cleaner as a Vulkan post-DXVK layer. | `VERIFIED` + `REFERENCE-CODE` |
| **Special K (`SpecialK64.dll`)** | `dxgi.dll` or global SKIF injection | **HIGH:** Swapchain Flip-Model overrides conflict with Phase 17.1 `PRES-01` (`D3D11FlipModel=1`); Special K FPS limiter conflicts with `FrameLimiter` + Reflex/Anti-Lag 2 single-owner pacing. | **CRITICAL:** Hooking DXGI `Present` after `AmdFsrFgBackend` / `NvidiaStreamlineFgBackend` wraps `D3D12ProxyPresenter`'s swapchain risks resize deadlocks or black screen. | Windows-only (`SpecialK64.dll` not used under Proton). | `REFERENCE-CODE` + `VERIFIED` |
| **RTSS (`RTSSHooks64.dll`)** | Global Detours / IAT `Present` hook | **MEDIUM:** RTSS FPS limiter violates Phase 17 single-owner pacing (double-sleep with `FrameLimiter`, Reflex, or Anti-Lag 2); OSD itself is generally safe. | **HIGH:** OSD hooks the visible `D3D12ProxyPresenter` swapchain (must not be injected before FG optical flow); RTSS frame cap breaks FG pacing. | Windows-only (Linux equivalent is **MangoHud**). | `REFERENCE-CODE` + `VERIFIED` |
| **Steam / Discord / NVIDIA App / AMD Adrenalin** | In-process `Present` / Vulkan layer hooks | **LOW–MEDIUM:** Generally compatible; AMD Anti-Lag 2 OSD (`Alt+Shift+L`) and NVIDIA App overlay coexist cleanly when `DllMain` avoids loader lock. | **MEDIUM:** Overlays hooking D3D11 `Present` disappear under FG child swapchain unless they also hook D3D12 `Present` (Steam/Discord/NVIDIA App hook DXGI generically, so they attach to `D3D12ProxyPresenter`). | **MangoHud** & Steam Overlay operate as Vulkan layers post-DXVK/vkd3d-proton (safe order). | `REFERENCE-CODE` + `EXPERIMENTAL` |

---

## 2. EDHM-UI / 3Dmigoto (`d3d11.dll`, `d3dcompiler_47.dll`, `nvapi64.dll`) Coexistence (`VERIFIED` + `REFERENCE-CODE` + `EXPERIMENTAL`)

### 2.1 Exact `HEAD` Shader & 3-Layer `UiLayer` Reality (`VERIFIED`)

Runtime HUD classification in `HEAD` executes inside **`src/context_census.cpp`** ([`L2846-L2961`](../src/context_census.cpp#L2846-L2961): `isConfirmedShipCockpitHudPair`, `isPrimaryCockpitHudShaderPair`, `isHudShaderPair`, `isGlassShaderPair`, and the fast-path switch `isCandidateHudGlassOrStencilVs`) and is mirrored in **`UiLayer::shouldInterceptDraw`** ([`src/ui_layer.cpp`](../src/ui_layer.cpp#L943-L987)). Intercepted draws are routed into EDPE's **3-layer native-resolution `UiLayer`** ([`src/ui_layer.h`](../src/ui_layer.h#L91-L101), [`src/ui_layer.cpp`](../src/ui_layer.cpp#L874-L890)):
- `hdrLayerTex_` (`R16G16B16A16_FLOAT`) — Pass 35 emissive/additive holographic cockpit HUD before tonemap re-issue (`beginTonemapReissue`);
- `ldrLayerTex_` (`R8G8B8A8_UNORM`) — post-tonemap / LDR UI elements and visor delta (`EID 18188`);
- `multLayerTex_` (`R8G8B8A8_UNORM`) — multiplicative/darkening UI masks.

After the Elite Dangerous 4.5.0.0 update, `UiLayer::shouldInterceptDraw` ([`src/ui_layer.cpp`](../src/ui_layer.cpp#L943-L987)) contains two distinct groups when `isHdrTarget == true`:

1. **Already EDHM-Resilient (`src/ui_layer.cpp#L948-L962`) — 16 Pure UI `VS-only` Hashes:**
   - `0x81216C77F90DEDD6ull`, `0x9A80F437CC6C9D3Cull` *(4.5+ cockpit holo panels)*, `0x1989E6D3B405FDE0ull`, `0x925ACEDA0153AA5Bull`, `0xB7790CBFC6554097ull` *(flight HUD vector lines — already works with EDHM PS `0xB1CA8D8EEF7C886D`, noted at [`src/context_census.cpp#L2903`](../src/context_census.cpp#L2903))*, `0xE508648660A352B2ull`, `0x1A6EE8FA9FE4F7B6ull` *(4.5+)*, `0x5DA53D8B0133341Eull`, `0x78851FEC3D9213EDull` *(4.5+)*, `0xDF3503CD07F9B10Cull`, `0x5453D19B6D362364ull`, `0x44DDCDEBAEA137D8ull`, `0xA2C2D5510BF1926Dull`, `0x9B34C331902DC1EDull`, `0x9611A454527F7FEBull`, `0xB932058F26B76691ull`.
   - Because these 16 vertex shaders match **independently of `psHash`**, EDHM pixel-shader replacements on them continue to separate cleanly.
2. **Vulnerable to EDHM PS Overrides (`src/ui_layer.cpp#L963-L986`) — 21 Distinct VS Hashes / 28 Exact `(vsHash, psHash)` Pairs:**
   - Covers frosted-glass/stencil backdrops (`0x2CECEC3065EF0D4Aull` × `0xA4D03619D631B186ull` and 4.5+ `0x0465548F9DE478A3ull` × `0x59A23EE4E4F29063ull`), 3D schematic ship/target holograms (`0x5559BD94B6852E83ull` and 4.5+ `0x8F0406C30FE7F2DCull`, 2 PS variants each), hologram icon core (`0xF8D8A92E96419901ull`), radar triangles (`0x1989B75BF034ECC3ull`, 2 PS variants), orbit lines (`0xC7FA0C0F5DD49180ull` / `0x922068CF3AB866A7ull`), supercruise bars (`0xA47A3315FFF5E2E4ull`), curved holo panels (`0x27CC03C6B975C020ull`, `0x320587120A79EEC0ull`), space dust (`0x9BFC7FD232328391ull` / `0x72A645B0F8726E57ull`, `0xE904D334BC8B11EAull`), HDR UI text/icons/widgets (`0x1012E00B3CB44469ull`, `0xA3E5D3FCBC1165F8ull`, `0x1E8D013722FE71B8ull`), and Galaxy/System Map (`0x12382D2EA45E9632ull` / `0xF576B509683F05FCull`, `0xC31238331D8AC3D4ull` / `0x9B1195D037242B7Aull` × 3 PS variants).
   - **Important Correction vs. Older Docs (`VERIFIED`):** `0xB12F7A618E1BDE98ull` is **no longer** in `UiLayer::shouldInterceptDraw` — it is explicitly excluded in [`src/context_census.cpp#L2896`](../src/context_census.cpp#L2896) because it is shared with planetary rings and on-foot 3D world shaders (Issue #11). Likewise, non-hologram PS variants of `0x5559BD94B6852E83ull` / `0x8F0406C30FE7F2DCull` render 3D world geometry, which is why blindly turning all 21 paired VS hashes into unconditional VS-only matching would corrupt world draws.
3. **Existing Structural Frosted-Backdrop Guard (`VERIFIED`):**
   - `observedCreatePixelShader()` ([`src/d3d11_proxy.cpp`](../src/d3d11_proxy.cpp#L103-L126)) already runs `edpe::isFrostedBackdropPixelShader()` ([`src/dxbc_fanout.h`](../src/dxbc_fanout.h#L986)) and caches `kEdpePsFrostedBackdropGuid` on every created PS. `context_census.cpp` ([`L4196-L4202`](../src/context_census.cpp#L4196-L4202)) combines that structural DXBC flag with 4 known frosted PS hashes (`0xA4D03619D631B186`, `0x59A23EE4E4F29063`, `0x0146ABCC53240479`, `0x72B92CF7CB0182D0`) so frosted backdrops pass through to Cobra's pre-tonemap HDR scene (preventing Issue #34 dark-box artifacts) even if EDHM tints their pixel shader while preserving the `SV_Position.xy * cb1[332].zw` blurred-HDR `t0` sample.

### 2.2 Prerequisite Fix: Cooperative `d3d11.dll` Forwarding (`VERIFIED` Gap → `P0` Fix)

Before any HUD shader fallback can help EDHM users, EDPE must stop silently bypassing a local `d3d11.dll` when `installD3D11Hooks()` patches the game's IAT:
- **Root Cause (`VERIFIED`):** `EdpeD3D11CreateDevice` ([`src/d3d11_proxy.cpp#L641`](../src/d3d11_proxy.cpp#L641)) and `EdpeD3D11CreateDeviceAndSwapChain` ([`src/d3d11_proxy.cpp#L697`](../src/d3d11_proxy.cpp#L697)) always call `resolveRealSystemD3D11()` instead of forwarding to the saved original IAT target `s_orig_d3d11` / `s_orig_d3d11_sc`.
- **Proposed Cooperative Forwarding (`EXPERIMENTAL`):**
  1. Add `[Proxy] ChainD3D11Dll=Auto` (`Auto` | `Off` | `<filename>`, default `Auto`).
  2. On the outer call (`t_d3d11CreateDepth == 0`): if `ChainD3D11Dll=Off`, call `resolveRealSystemD3D11()` directly; if `ChainD3D11Dll=<path>`, load the explicit DLL via `LoadChainedOrSystemDll()` (with pre-load canonical/file-index self-chain guard, falling back fail-open to `resolveRealSystemD3D11()`); if `ChainD3D11Dll=Auto`, forward to the saved original IAT target `s_orig_d3d11` / `s_orig_d3d11_sc` **only** when that target is non-null, does not point back to EDPE (`EdpeD3D11CreateDevice*`), and belongs to a non-`System32`, non-RenderDoc `d3d11.dll` in the game directory. On any nested call (`t_d3d11CreateDepth > 0`, e.g. when 3Dmigoto calls `System32\d3d11.dll` internally), unconditionally call `resolveRealSystemD3D11()` (preventing infinite recursion). If the chained call fails, fail open to `resolveRealSystemD3D11()`.
  3. **Wrapper & Bridge Interaction (`EXPERIMENTAL`):** When `EdpeD3D11CreateDevice*` forwards to 3Dmigoto's `d3d11.dll`, the returned `*device` is 3Dmigoto's `HackerDevice*`. `hookShaderCreation(*device)` ([`src/d3d11_proxy.cpp#L668`](../src/d3d11_proxy.cpp#L668)) hooks `HackerDevice`'s vtable (observing stock or replaced shader creation depending on whether 3Dmigoto intercepts at `CreatePixelShader` vs `PSSetShader`), while `D3D11D3D12Bridge` queries `ID3D11Device1`/`ID3D11Device5` for shared NT handles/fences and fails open cleanly to `No-FG` / D3D11 if a third-party wrapper does not expose those interfaces.

### 2.3 Comparing EDHM HUD Classification Methods (`EXPERIMENTAL`)

| Method | Mechanism | Pros | Risks / Limitations | Verdict |
|:---|:---|:---|:---|:---|
| **Tier 1: Context-Gated VS Fallback** | Keep the 16 VS-only hashes + 28 exact `(vsHash, psHash)` pairs as zero-cost fast path. On a `psHash` miss for the 21 paired VS hashes (excluding world-shared `0x5559BD94B6852E83` / `0x8F0406C30FE7F2DC` outside cockpit holo state), allow interception **only** when: (1) Pass 35 HDR HUD phase is latched by ≥1 confirmed VS-only/exact HUD draw on current `RTV0`, (2) `DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO` (extending `ContextShadowState` in `src/context_state_shadow.h` with a POD `depthWriteZero` flag captured in `OMSetDepthStencilState` — zero per-draw getter lock and no raw `ID3D11DepthStencilState*` retention), and (3) `[HUD] EdhmCompatMode = Auto \| Force \| Off` is armed. | Zero new per-draw D3D11 getters (uses existing `ContextShadowState`); handles 95%+ of EDHM-UI themes automatically; strict fail-open outside Pass 35. | Does not catch an EDHM mod that replaces a **Vertex Shader** (`vsHash` changes); requires careful exclusion of `isFrostedBackdrop` and `isDarkenBlend`. | **P0 (Primary)** |
| **Method A: Structural / State-Based Classifier (`VIS-04`)** | Extend Tier 1 with structural checks from [`elite_dangerous_optimization_roadmap.md#vis-04`](elite_dangerous_optimization_roadmap.md#vis-04-hash-resilient-structural-hud-detection-edhm--3dmigoto-coexistence-phase-19): verify Pass 35 HDR `RTV0` (`R11G11B10_FLOAT` / `R16G16B16A16_FLOAT`), `DepthWriteMask == ZERO`, blend-state bucket (`additive`/`alpha` → `hdrLayerTex_`, `multiply`/`darken` → `multLayerTex_` or HDR pass-through), `cb0`/`cb1` size signature, and resolution-independent frosted-backdrop exclusion (`isFrostedBackdropPixelShader()` + `t0` blurred-HDR SRV at `renderW/8 × renderH/8 ± 2 px`). | Survives both EDHM PS overrides and minor Frontier shader recompiles; directly prevents Issue #34 at 1080p/1440p/4K/ultrawide; aligns 1:1 with `VIS-04`. | Higher risk of false positives on forward transparencies (space dust, rings, particles) if used without the VS allowlist; must stay scoped to latched Pass 35 HUD window with opt-out `[HUD] StructuralHudMatch=0\|1`. | **P1 (Secondary / `VIS-04`)** |
| **Method B: Read-Only `d3dx.ini` / `ShaderFixes` Introspection** | On startup (outside `DllMain`), check if `d3dx.ini` and `ShaderFixes/` exist alongside a non-System32 `d3d11.dll`; parse read-only `[System] proxy_d3d11` and count active `[ShaderOverride*]` sections purely for diagnostics (`edpe.log` / `F5`) and auto-arming `EdhmCompatMode=Auto`. Never modify user `d3dx.ini` files. | Gives exact diagnostic clarity (distinguishes EDHM/3Dmigoto from a stray ReShade/DXVK `d3d11.dll`); detects conflicting `[System] proxy_d3d11` loops before they happen. | 3Dmigoto INI syntax supports `include=` directives and wildcards; parsing shader hashes from `ShaderFixes/*.txt` filenames is brittle because 3Dmigoto uses FNVA/CRC32C while EDPE uses 64-bit `EdpeShaderHash`. Use **strictly for detection & diagnostics**, not hash mapping. | **P1 (Diagnostics Only)** |
| **Method C: `[HUD]` Allowlist + `DEV=1` Pass 35 Capture Export** | Support `[HUD] CustomPixelShaders=` and `[HUD] CustomVertexShaders=` (comma-separated 64-bit hex) in `edpe.ini`, plus a `DEV=1` button/hotkey to log unmatched `(vsHash, psHash, blend, depthWrite, rtvFmt)` tuples seen during latched Pass 35 into `edpe.log`. | Handles custom/third-party EDHM themes that replace a Vertex Shader; zero risk to default users; simplifies community bug reports after Frontier patches. | Manual user/maintainer workflow; not a zero-config fix on its own. | **P1 (Escape Hatch)** |

### 2.4 Critical Collision: 3Dmigoto `nvapi64.dll` vs. Phase 17.3 NVIDIA Reflex D3D11 (`VERIFIED` + `REFERENCE-CODE`)

- **The Conflict:** Standard 3Dmigoto / EDHM-UI installations frequently place a custom **`nvapi64.dll`** wrapper in the game directory (`EliteDangerous64.exe` folder) to hook stereo/driver queries. In Phase 17.3 ([`docs/phase-17-low-latency-framework-research.md`](phase-17-low-latency-framework-research.md)), EDPE's `NvidiaReflexD3D11Backend` dynamically loads `nvapi64.dll` and calls `NvAPI_QueryInterface` for Reflex interface IDs (`NvAPI_D3D_SetSleepMode` `0xAC1CA9E0`, `NvAPI_D3D_Sleep` `0x852CD1D2`, `NvAPI_D3D_SetLatencyMarker` `0xD9984C05`, `NvAPI_D3D_GetLatency` `0x1A587F9C`). If Phase 17.3 uses bare `LoadLibraryW(L"nvapi64.dll")`, Windows searches the application directory first and loads **3Dmigoto's older `nvapi64.dll` wrapper**, which may either lack the Reflex interface IDs (silently breaking Reflex) or fail when paired with real `ID3D11Device*` vs. 3Dmigoto's `HackerDevice*`.
- **Safe Resolution (`VERIFIED` Win32 Rule → `P0` Requirement for Phase 17.3 & 19.1):**
  1. Resolve `nvapi64.dll` via **`LoadSystemDll(L"nvapi64.dll")`** ([`src/system_dll.h#L9-L26`](../src/system_dll.h#L9-L26), using `GetSystemDirectoryW` + `LOAD_LIBRARY_SEARCH_SYSTEM32`) so EDPE always binds the genuine NVIDIA driver `System32\nvapi64.dll` (and on Wine/Proton resolves `dxvk-nvapi` installed in the prefix `system32`).
  2. Validate `NvAPI_QueryInterface` returns non-null pointers for all required Reflex IDs; if any check fails (e.g., older driver or non-NVIDIA GPU), fail open cleanly without crashing.
  3. If a non-`System32` `nvapi64.dll` is detected in the process (`EnumProcessModules` / `GetModuleFileNameW`), log a clear `EDPE: detected local nvapi64.dll (3Dmigoto/EDHM); Reflex bound to System32\nvapi64.dll` message in `edpe.log` and `F5` diagnostics.

---

## 3. ReShade (v5/v6), Proxy Chaining & Alternative Loading Methods (`VERIFIED` + `REFERENCE-CODE` + `EXPERIMENTAL`)

### 3.1 Current `[Proxy] ChainDxgiDll` Audit (`VERIFIED`)

Inspecting [`src/dxgi_proxy.cpp`](../src/dxgi_proxy.cpp#L39-L167), [`src/dxgi_proxy.def`](../src/dxgi_proxy.def#L1-L14), [`src/system_dll.h`](../src/system_dll.h#L28-L61), and [`src/config.h`](../src/config.h#L330-L334) confirms:
- **What Works Today:** `resolveBackendDxgi()` ([`src/dxgi_proxy.cpp#L39-L57`](../src/dxgi_proxy.cpp#L39-L57)) is called inside `syncConfigOnce()` (`L69`), well outside `DllMain` (zero loader-lock violation). `LoadChainedOrSystemDll()` ([`src/system_dll.h#L28-L61`](../src/system_dll.h#L28-L61)) resolves relative paths against `EliteDangerous64.exe`'s directory, guards against self-load (`mod == selfMod`), and fails open to `LoadSystemDll(L"dxgi.dll")` on error.
- **Identified Gaps in `HEAD`:**
  1. **Missing `RESHADE_DISABLE_LOADING_CHECK=1`:** Official ReShade v5.x/v6.x checks `GetEnvironmentVariableW(L"RESHADE_DISABLE_LOADING_CHECK", ...)` during initialization and aborts if another `dxgi.dll` proxy is already loaded in the process (`REFERENCE-CODE`: `crosire/reshade`, `optiscaler/OptiScaler`). EDPE does not yet set this environment variable before calling `LoadChainedOrSystemDll()`.
  2. **Minimal DXGI Export Surface:** [`src/dxgi_proxy.def`](../src/dxgi_proxy.def#L1-L14) currently exports only `CreateDXGIFactory`, `CreateDXGIFactory1`, and `CreateDXGIFactory2` (plus `D3D11CreateDevice*` and `EDPE_*` test exports). Forwarding additional DXGI exports (`DXGIDeclareAdapterRemovalSupport`, `DXGIGetDebugInterface1`) is not yet implemented; adding fail-open forwarding for them protects tools or newer Win11 runtimes that query them.
  3. **No Auto-Discovery:** Users must manually edit `[Proxy] ChainDxgiDll=` in `edpe.ini`.
  4. **Resize (`Alt+Enter`) & Phase 17.1 Flip Model (`PRES-01`):** When `ChainDxgiDll` points to ReShade, ReShade wraps the swapchain returned by `CreateSwapChain*`, and EDPE hooks the vtable on the returned pointer in `observedCreateSwapChain` ([`src/dxgi_observer.cpp#L135-L166`](../src/dxgi_observer.cpp#L135-L166)). Under `D3D11FlipModel=1` (Phase 17.1), EDPE modifies `DXGI_SWAP_CHAIN_DESC` *before* calling `original(...)` (which enters ReShade), so ReShade sees the Flip-model descriptor cleanly — **provided** `observedResizeBuffers()` ([`src/dxgi_observer.cpp#L100-L108`](../src/dxgi_observer.cpp#L100-L108)) releases EDPE's backbuffer RTVs before forwarding to ReShade's `ResizeBuffers` (already satisfied by `UiOnResize(swap_chain)` at `L102`).

### 3.2 Critical Gap: ReShade Under Active Frame Generation (`D3D12ProxyPresenter`) (`VERIFIED` + `EXPERIMENTAL`)

When **AMD FSR FG** (Phase 14) or **NVIDIA DLSS-G** (Phase 15) is active:
- `observedPresent()` ([`src/dxgi_observer.cpp#L306-L310`](../src/dxgi_observer.cpp#L306-L310)) **skips** `original(swap_chain, sync_interval, flags)` on the game's D3D11 swapchain and presents via `D3D12ProxyPresenter` ([`src/d3d12_presenter.cpp#L116-L169`](../src/d3d12_presenter.cpp#L116-L169)), which creates its D3D12 swapchain directly from `LoadSystemDll(L"dxgi.dll")` on child window `EDPE_FgOverlay`.
- **Consequence (`VERIFIED`):** Chaining ReShade solely via `[Proxy] ChainDxgiDll` works in **`No-FG`**, but **ReShade effects and ReShade's `Home` overlay vanish completely as soon as FG activates**! Conversely, naively routing `D3D12ProxyPresenter`'s factory through `ReShade64.dll` risks putting ReShade *inside* `AmdFsrFgBackend` / `NvidiaStreamlineFgBackend`'s wrapped swapchain (breaking `FfxFsr3Upscaler` / Streamline swapchain ownership, feeding sharpened/grainy output into optical flow, or double-processing interpolated frames).

### 3.3 Evaluation of ReShade & Alternative Loading Methods (`REFERENCE-CODE` + `EXPERIMENTAL`)

| Method | Mechanism | Pros | Risks / Limitations | FG & Phase 17 Compat | Verdict |
|:---|:---|:---|:---|:---|:---|
| **Method 1: Extended `[Proxy] ChainDxgiDll` + `ReShadeDisableLoadingCheck=1` + Auto-Discovery** | Before `LoadChainedOrSystemDll()` in `resolveBackendDxgi()`, if `[Proxy] ReShadeDisableLoadingCheck=1` (default `1` when chained DLL matches `reshade*` or explicit), call `SetEnvironmentVariableW(L"RESHADE_DISABLE_LOADING_CHECK", L"1")`. Add opt-in `[Proxy] AutoDiscoverProxy=0\|1` probing `ReShade64.dll` / `dxgi_reshade.dll` when `ChainDxgiDll` is empty. Forward `DXGIDeclareAdapterRemovalSupport` fail-open. | Zero loader-lock risk; works identically on Windows and Wine/Proton; clean post-upscale order in `No-FG` (ReShade hooks downstream of EDPE's `observedPresent` → runs after `UiCompositePass` and `UiOnPresent`, or before `UiOnPresent` if hooked in reverse). | **Does not render during FG** (`D3D12ProxyPresenter` uses system `dxgi.dll` and skips D3D11 `Present`). | `No-FG` + Phase 17 (`PRES-01`/`PRES-02`): **Full**. `FG`: **Inactive (bypassed safely)**. | **P0 (Ship in 19.1)** |
| **Method 2: ReShade Add-on Bridge (`reshade::api::effect_runtime`)** | Ship a tiny optional ReShade v6 Add-on (`.addon64`) or detect ReShade Add-on API exports so ReShade executes its effect pass explicitly on EDPE's **post-upscale / post-`UiLayer` texture** (before `FgRuntime::onPresent` feeds the shared bridge texture, or on the final D3D12 backbuffer via `reshade::addon_event::present` after FG). | **Only clean Windows solution for ReShade + FG**: avoids optical-flow corruption (if post-FG) or double-processing (if pre-FG HUD-clean), and keeps ReShade's `Home` UI visible on `EDPE_FgOverlay`; can also expose EDPE's native-res or render-res `DSV #2` directly to ReShade depth shaders! | Requires ReShade **with Full Add-on Support** (ReShade's non-addon build disables `.addon64` in online/multiplayer titles, and Elite Dangerous is always-online — ReShade's standard build disables depth access on network activity!). High maintenance surface across ReShade ABI bumps. | `No-FG` & `FG`: **Full** (requires ReShade Add-on build). | **P2 (Research / Optional Companion)** |
| **Method 3A: Reverse Chaining via 3Dmigoto `[System] proxy_d3d11`** | Let EDHM (`d3d11.dll`) load first and chain EDPE via `d3dx.ini` `[System] proxy_d3d11 = edpe_d3d11.dll`, leaving `dxgi.dll` free for ReShade or Special K. | Frees `dxgi.dll` slot for ReShade / Special K without renaming them. | **Breaks EDPE's early DXGI lifecycle:** EDPE hooks `CreateDXGIFactory*` (`src/dxgi_proxy.cpp`) before device creation to wrap `CreateSwapChain*` (needed for `PRES-01` Flip Model and swapchain observation). Also couples EDPE to 3Dmigoto's `d3dx.ini` config and fails when EDHM is not installed. | Breaks `PRES-01` early factory hook; fragile with FG. | **Rejected as Default** *(document only as unsupported workaround)* |
| **Method 3B: Reverse Chaining via ASI Loader (`dinput8.dll` / `version.dll` / `winmm.dll`) or Special K Plugin** | Load EDPE (`edpe.asi` / `edpe.dll`) via Ultimate ASI Loader (`version.dll` / `winmm.dll` / `dinput8.dll`) or Special K's `[Import.*]` plugin system, and rely exclusively on IAT / inline hooks for DXGI & D3D11. | Eliminates `dxgi.dll` file collision with ReShade and Special K completely. | **Severe conflicts in EDPE `HEAD`:** (1) `dinput8.dll` collides directly with EDPE's own `installInputHooks()` ([`src/input_hook.cpp#L270-L304`](../src/input_hook.cpp#L270-L304)), which IAT-patches `DINPUT8.dll!DirectInput8Create` and hooks `IDirectInput8W::CreateDevice` vtable slot 3; (2) `version.dll`/`winmm.dll` loaders execute inside or right after `DllMain` timing where IAT patching `dxgi.dll` races with Steam/ReShade/Special K; (3) breaks Proton `WINEDLLOVERRIDES="dxgi=n,b"` simplicity and doubles support matrix. | High risk of hook-order races with `PRES-01` & FG; `dinput8.dll` directly conflicts with `SafeDirectInputDeviceProxy`. | **Rejected** *(keep `dxgi.dll` as single canonical entrypoint)* |

### 3.4 ReShade `Generic Depth` Alignment with Cobra `DSV #2` (`VERIFIED`)

- Cobra's primary scene depth buffer (`DSV #2`, `DXGI_FORMAT_R32G8X24_TYPELESS`, reversed-Z infinite projection $B = 0.025$, cleared to `0.0`) is bound at **render resolution** when `<SSAAMultiplier> < 1.0` (e.g. `1706×960` for `2560×1440` Quality), whereas the final swapchain backbuffer is at **output resolution** (`2560×1440`).
- **Required ReShade Settings (Document in User Guide & `F5` Tooltip):**
  - `RESHADE_DEPTH_INPUT_IS_REVERSED=1`, `RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN=0`, `RESHADE_DEPTH_INPUT_IS_LOGARITHMIC=0`.
  - Enable `Generic Depth` aspect-ratio / resolution matching (or auto-scale) when using DLSS/FSR/XeSS below `1.0x` scale.
  - EDPE must **never** alter `DSV #2`'s clear value or bind signature so `Generic Depth` heuristics can still locate it.
  - *Note on Online Detection:* Official non-addon ReShade automatically disables depth buffer access when it detects network traffic (always true in Elite Dangerous); depth-dependent ReShade effects (RTGI, MXAO, DOF) require ReShade's Add-on build.

---

## 4. Interaction with Frame Generation (Phases 13–15), Low Latency (Phase 17), Special K, RTSS & System Overlays (`VERIFIED` + `REFERENCE-CODE`)

### 4.1 Render-Pipeline Order: `No-FG` vs. `FG-Active` (`VERIFIED`)

#### Mode A: `No-FG` (Native D3D11 + Optional Phase 17.1 Flip Model `PRES-01`)
```mermaid
flowchart LR
    Game["Elite / Cobra D3D11"] --> EDHM["Optional EDHM / 3Dmigoto (d3d11.dll via ChainD3D11Dll)"]
    EDHM --> Scene["Low-Res Scene + DSV #2 + MotionPass"]
    Scene --> Upscale["EDPE IUpscalerBackend (DLSS / FSR / XeSS / DittoSR / TAAv2)"]
    Upscale --> UIComp["EDPE UiLayer (3-Layer Native HUD Composite)"]
    UIComp --> ImGui["EDPE Dear ImGui (F5 / F7 HUD)"]
    ImGui --> ReShade["Optional ReShade64.dll (via ChainDxgiDll, Post-Upscale)"]
    ReShade --> Overlays["RTSS / Steam / Discord / NVIDIA / AMD Overlays"]
    Overlays --> Present["D3D11 IDXGISwapChain::Present (BitBlt or Phase 17.1 Flip Model)"]
    Present --> Pacing["Single-Owner Pacing (Reflex / Anti-Lag 2 DX11 / FrameLimiter)"]
```

#### Mode B: `FG-Active` (Phases 13–15: `D3D11D3D12Bridge` + `D3D12ProxyPresenter`)
```mermaid
flowchart LR
    Game["Elite / Cobra D3D11"] --> EDHM["Optional EDHM / 3Dmigoto (d3d11.dll)"]
    EDHM --> Upscale["EDPE IUpscalerBackend (HUD-Less World)"]
    Upscale --> Pack["UiLayer + FgUiPackPass (RGBA16F UI) + ImGui"]
    Pack --> Bridge["D3D11D3D12Bridge (NT Shared Handles + Fences)"]
    Bridge --> FG["AmdFsrFgBackend / NvidiaStreamlineFgBackend (D3D12)"]
    FG --> ChildSC["D3D12ProxyPresenter (Flip-Model Swapchain on EDPE_FgOverlay, System dxgi.dll)"]
    ChildSC --> D3D12Ov["D3D12-Aware Overlays (Steam / Discord / NVIDIA / RTSS / MangoHud)"]
    D3D12Ov --> Present12["D3D12 IDXGISwapChain4::Present (D3D11 Present Skipped)"]
    Present12 --> FGPacing["FG Pacing (sl.reflex or Anti-Lag 2 DX12 + FrameLimiter)"]
```

> **Key Architectural Contrast (`VERIFIED`):** In Mode B, `observedPresent()` ([`src/dxgi_observer.cpp#L310`](../src/dxgi_observer.cpp#L310)) does **not** call `original(swap_chain, ...)`. Any D3D11-only hook attached solely to the game's original swapchain (including `ChainDxgiDll`-loaded ReShade) is cleanly bypassed while FG runs, and resumes automatically if FG stands down or turns off.

### 4.2 Phase 17 Low Latency & Single-Owner Pacing Rules (`VERIFIED` against `docs/phase-17-low-latency-framework-research.md`)

Phase 17 establishes a strict **Single-Owner Pacing Invariant** (zero double-sleep across `No-FG`, `FSR-FG`, and `DLSS-G`). Third-party tools can violate this invariant in three ways:

1. **FPS Limiter Collisions (`RTSS` / `Special K` vs. `FrameLimiter` + `Reflex` / `Anti-Lag 2`):**
   - If a user sets an FPS cap in **RTSS** (`RTSSHooks64.dll`) or **Special K** (`SpecialK64.dll`) while EDPE has `[FrameLimiter] GameFpsLimit > 0`, `VrrAutoCap=1`, `sl.reflex` (DLSS-G), NVAPI Reflex, or AMD Anti-Lag 2 active, two independent sleep timers fight over the same frame boundary, causing sawtooth frametime spikes or halving effective FPS.
   - **EDPE Action:** Detect `RTSSHooks64.dll` and `SpecialK64.dll` via `GetModuleHandleW`. When either is loaded alongside active EDPE pacing (`GameFpsLimit > 0` or `[Latency] Mode > 0` or FG active), display a non-blocking warning in the `F5` Latency / Mod Ecosystem section advising the user to set the external limiter to `0` (unlimited) or set EDPE `GameFpsLimit=0`.
2. **Swapchain Flip Model Collisions (`Special K` vs. Phase 17.1 `PRES-01` & `D3D12ProxyPresenter`):**
   - Special K aggressively upgrades D3D11 swapchains to Flip Model (`FlipDiscard`), adjusts `MaxFrameLatency`, and inserts waitable swapchain handles. If both Special K and EDPE's `[Latency] D3D11FlipModel=1` (`PRES-01`) or `[Latency] WaitableSwapChain=1` mutate `DXGI_SWAP_CHAIN_DESC`, `CreateSwapChain*` can fail or deadlock on resize.
   - **EDPE Action:** When `SpecialK64.dll` is detected at `CreateSwapChain*` time, log a warning and automatically stand down `D3D11FlipModel` / `WaitableSwapChain` / `MaxFrameLatency` (fail-open to Special K's swapchain management) unless the user explicitly overrides.
   - **Special K + FG Warning (`REFERENCE-CODE`: `OptiScaler/dllmain.cpp`):** If `SpecialK64.dll` hooks DXGI `Present` *after* FidelityFX or Streamline wraps `D3D12ProxyPresenter`'s swapchain, swapchain resize/teardown can deadlock. Warn loudly in `F5` / `edpe.log` when `SpecialK64.dll` is active concurrently with `FSR-FG` or `DLSS-G` (recommend disabling Special K when using EDPE Frame Generation).
3. **System Overlays (`Steam`, `Discord`, `NVIDIA App`, `AMD Adrenalin`):**
   - `GameOverlayRenderer64.dll` (Steam), `DiscordHook64.dll` (Discord), and `nvspcap64.dll` / NVIDIA App hook `IDXGISwapChain::Present` globally. Because `D3D12ProxyPresenter` uses standard `CreateSwapChainForHwnd` on `EDPE_FgOverlay`, D3D12-capable overlays attach after FG interpolation (clean, un-interpolated overlay text).
   - **Loader-Lock Invariant (`VERIFIED`):** Keeping `DllMain` (`src/dllmain.cpp`) free of `LoadLibrary*` prevents deadlocks with Steam/Discord/NVIDIA injection threads.

---

## 5. Linux / Proton / SteamOS Ecosystem Compatibility (`VERIFIED` + `REFERENCE-CODE` + `EXPERIMENTAL`)

EDPE already ships extensive Wine/Proton hardening ([`docs/linux-proton-and-renderdoc-research.md`](linux-proton-and-renderdoc-research.md)): `isRunningUnderWine()` (`src/config.h`), `CbMapBounce` (`src/cb_map_bounce.h`), `classifyGpuVendor()` spoof guard (`src/gpu_vendor.h`), Wine-safe `atomic_file.h`, `D3D11D3D12Bridge` using `LoadSystemDll(L"d3d12.dll")`, and `WrapDirectInputKeyboard=0` default under Wine. Extending Phase 19 to Linux/Proton adds four ecosystem considerations:

### 5.1 `WINEDLLOVERRIDES` & `[Proxy] ChainDxgiDll` with DXVK (`VERIFIED` + `EXPERIMENTAL`)
- **Standard EDPE on Proton (`VERIFIED`):** `WINEDLLOVERRIDES="dxgi=n,b"` forces Wine to load EDPE's local `dxgi.dll` first (`n`), while `LoadSystemDll(L"dxgi.dll")` (`GetSystemDirectoryW` + `LOAD_LIBRARY_SEARCH_SYSTEM32`) resolves Proton's prefix `system32\dxgi.dll` — which is **DXVK's `dxgi.dll`**!
- **Chaining ReShade on Proton (`EXPERIMENTAL`):** Setting `WINEDLLOVERRIDES="dxgi=n,b"` with `[Proxy] ChainDxgiDll=ReShade64.dll` + `ReShadeDisableLoadingCheck=1` creates the chain:
  `EliteDangerous64.exe` → `EDPE dxgi.dll` → `ReShade64.dll` → `system32\dxgi.dll` (DXVK).
  Because ReShade internally loads `system32\dxgi.dll` via `GetSystemDirectoryW`, it forwards cleanly to DXVK in `No-FG` mode. **Caveat:** Some Proton prefixes ship `d3dcompiler_47.dll` as Wine builtin; ReShade shaders require native `d3dcompiler_47.dll` (`d3dcompiler_47=n,b`).

### 5.2 `vkBasalt` vs. ReShade on Linux/Proton (`REFERENCE-CODE` + `EXPERIMENTAL`)
- **`vkBasalt`** (`ENABLE_VKBASALT=1`) is a native Linux Vulkan post-processing layer that executes **after DXVK / vkd3d-proton** on the final Vulkan swapchain image and supports ReShade `.fx` shaders (`CAS`, `LumaSharpen`, `LUT`, `SMAA`, `FakeHDR`).
- **Why `vkBasalt` Is Superior to Windows ReShade Under Proton:**
  1. **Zero `dxgi.dll` / `d3d11.dll` proxy collisions** — requires no `ChainDxgiDll` and no `d3dcompiler_47` overrides.
  2. **Works identically in BOTH `No-FG` (DXVK) and `FG-Active` (`D3D12ProxyPresenter` via `vkd3d-proton`)** because both backends present through Vulkan!
  3. **Post-upscale & post-FG by construction** — never corrupts temporal history or FG optical flow.
- **Limitation:** `vkBasalt` has no in-game `Home` GUI (configured via `vkBasalt.conf` / GOverlay) and cannot read Cobra's D3D11 `DSV #2` depth buffer for depth-based shaders without Vulkan depth-capture heuristics.

### 5.3 `MangoHud` & `Gamescope` (`REFERENCE-CODE` + `EXPERIMENTAL`)
- **MangoHud (`mangohud %command%`):** Operates as a Vulkan implicit layer downstream of DXVK / `vkd3d-proton` (safe order relative to EDPE upscaling and FG). **Layer-order pitfall (`REFERENCE-CODE`):** If both `vkBasalt` and `MangoHud` are active, `vkBasalt` sharpening (`CAS`) can sharpen MangoHud's text if `vkBasalt` is ordered after MangoHud; use `ENABLE_VKBASALT=1` before `mangohud` or configure Vulkan layer ordering so MangoHud draws last. **Pacing note:** Disable MangoHud's `fps_limit` (`fps_limit=0`) whenever EDPE's `FrameLimiter` (`GameFpsLimit > 0`) or Reflex/Anti-Lag 2 is active to preserve Phase 17 single-owner pacing.
- **Gamescope (`gamescope -W ... -H ... -- %command%`):** Safe with EDPE `No-FG`; when running `FG-Active`, verify that `EDPE_FgOverlay` (`WS_CHILD` window, `src/fg_integration.cpp#L314-L320`) composites properly inside Gamescope's XWayland surface (`HYPOTHESIS` — needs SteamOS/Gamescope live test).

### 5.4 EDHM-UI on Linux / Proton (`REFERENCE-CODE` + `EXPERIMENTAL`)
- EDHM-UI ships a native Linux installer (`BlueMystical/EDHM_UI` releases) that places 3Dmigoto's `d3d11.dll`, `d3dcompiler_47.dll`, and `d3dx.ini` into the Elite Dangerous game folder and instructs users to set `WINEDLLOVERRIDES="d3d11=n,b"`.
- **Combined Launch Options with EDPE:**
  ```bash
  WINEDLLOVERRIDES="dxgi,d3d11,d3dcompiler_47=n,b" %command%
  ```
- **Critical Dependency:** Under Proton, 3Dmigoto's `d3d11.dll` loads DXVK's `system32\d3d11.dll` internally, while EDPE's `dxgi.dll` loads DXVK's `system32\dxgi.dll`. Until Phase 19.1 implements cooperative `d3d11.dll` forwarding (`ChainD3D11Dll=Auto`), EDPE's `installD3D11Hooks()` will bypass EDHM's `d3d11.dll` on Proton just as on Windows.

---

## 6. Input Coexistence, Diagnostics & Method Evaluation Matrix (`VERIFIED` + `EXPERIMENTAL`)

### 6.1 Hotkey, `WndProc` & `DirectInput8` Coexistence Matrix (`VERIFIED` in `src/ui.cpp` & `src/input_hook.cpp`)

EDPE installs a standard `WndProc` subclass (`SetWindowLongPtrW(GWLP_WNDPROC)` → `edpeWndProc` in [`src/ui.cpp#L301-L316`](../src/ui.cpp#L301-L316), chaining cleanly to `CallWindowProcW(ui.original_wndproc, ...)`) and wraps `IDirectInput8::CreateDevice` (`SysMouse` / `SysKeyboard`) in [`src/input_hook.cpp#L168-L304`](../src/input_hook.cpp#L168-L304) (`SafeDirectInputDeviceProxy` in [`src/dinput_proxy.h`](../src/dinput_proxy.h#L13-L106)), zeroing game input **only** while `UiMenuVisible()` is true (`F5` menu open).

| Tool | Default Hotkey(s) | Input Mechanism | Conflict with EDPE? | Mitigation / Rule |
|:---|:---|:---|:---|:---|
| **EDPE** | `F5` (Menu), `F7` (Perf HUD), `F1` (Update banner when visible), `F9` (`DEV=1` Jitter Recorder) | `edpeWndProc` ([`src/ui.cpp#L301-L316`](../src/ui.cpp#L301-L316)) + `UiProcessInput` ([`src/ui.cpp#L205-L298`](../src/ui.cpp#L205-L298)) + `SafeDirectInputDeviceProxy` (`src/dinput_proxy.h`) + `USER32` `ClipCursor`/`SetCursorPos`/`GetCursorPos` IAT hooks | Baseline owner | Swallows `WM_KEY*`/`WM_MOUSE*`/`WM_INPUT` **only** when `F5` menu is open (`menu_visible == true`). |
| **ReShade** | `Home` (Menu) | `WndProc` subclass (`CallWindowProcW` chain) | **Low:** Zero key overlap (`Home` vs `F5`/`F7`). If both menus open simultaneously, whichever subclass sits outermost consumes cursor clicks. | Keep `edpeWndProc` forwarding all non-EDPE keys when `!menu_visible`; close one overlay before opening the other. |
| **EDHM / 3Dmigoto** | `F11` (Reload shaders), `F10`/`Ctrl+Alt+...` (Theme hotkeys) | `GetAsyncKeyState` / `WndProc` | **None:** Zero key overlap with `F5`/`F7`/`F1`/`F9`. | Safe; EDPE never blocks `F11` when `F5` menu is closed. |
| **Special K** | `Ctrl+Shift+Backspace` (Control Panel) | `WndProc` + RawInput/DirectInput hooks | **Medium:** Competes on `ClipCursor` / `SetCursorPos` and `DirectInput8` wrapping if both menus open. | Close EDPE `F5` before opening Special K; disable Special K input hooks if cursor locks. |
| **AMD Anti-Lag 2** | `Alt+Shift+L` (OSD), `Right-Ctrl` (A/B toggle) | Driver-level overlay hook | **None:** Zero overlap with EDPE keys. | Safe (Phase 17.3/17.4). |
| **Steam / Discord / NVIDIA** | `Shift+Tab` / `Shift+\`` / `Alt+Z` | Out-of-process / `WndProc` hook | **None:** Standard modifier combos. | Safe. |

### 6.2 Diagnostic Visibility: `F5` UI & `edpe.log` (`EXPERIMENTAL`, Compatible with `.github/scripts/parse_issue_logs.py`)

To make multi-mod troubleshooting self-diagnosing, EDPE should scan loaded modules once after device/swapchain init (using `EnumProcessModules` / `GetModuleHandleW` + `GetModuleFileNameW`, outside `DllMain` and off the per-frame hot path) and surface a compact **Mod Ecosystem Status** block:

1. **`F5` Overlay (`Debug` Tab — always visible even when `DEV=0`; controls in `HUD & Visuals`):**
   - One-line summary badge per detected tool:
     - `EDHM / 3Dmigoto`: `Active (ChainD3D11 + Tier-1 HUD)` / `Bypassed (enable ChainD3D11Dll)` / `Not detected`
     - `ReShade`: `Chained (No-FG post-upscale)` / `Chained (paused while FG active)` / `Not detected`
     - `Special K`: `Detected (warning: disable Flip/FPS cap; unstable with FG)`
     - `RTSS`: `Detected (ensure RTSS FPS cap = 0 when EDPE pacing active)`
     - `nvapi64.dll`: `System32 (clean)` / `Local 3Dmigoto wrapper detected (Reflex pinned to System32)`
     - `Overlays`: `Steam`, `Discord`, `NVIDIA App`, `MangoHud` / `vkBasalt` (via `MANGOHUD=1` / `ENABLE_VKBASALT=1` env probe under Wine)
2. **Structured `edpe.log` Section (Extended in [`.github/scripts/parse_issue_logs.py`](../.github/scripts/parse_issue_logs.py#L178-L220)):**
   Follows the exact `--- Section ---` + `Key: Value` + `--------` block convention used by `--- GPU & Driver ---` in `edpe.log`:
   ```text
   --- Mod Ecosystem ---
   Proxy Chain DXGI: ReShade64.dll (RESHADE_DISABLE_LOADING_CHECK=1)
   Proxy Chain D3D11: d3d11.dll (EDHM / 3Dmigoto detected; d3dx.ini=yes)
   HUD Compat Mode: Auto (Tier-1 Context-Gated VS Fallback active)
   Local NVAPI: detected (Reflex pinned to System32\nvapi64.dll)
   Overlays & Injectors: Steam, RTSS (warn: verify RTSS FPS cap=0)
   Linux Layers: MangoHud=0, vkBasalt=1, Gamescope=0
   ------------------------------------------------------------
   ```

### 6.3 Consolidated Evaluation Matrix of Compatibility Methods

| Method | Mechanism | Pros | Risks / Limitations | FG & Phase 17 Compat | Linux / Proton Compat | Priority | Provenance |
|:---|:---|:---|:---|:---|:---|:---:|:---|
| **Cooperative `ChainD3D11Dll`** | Forward outer `EdpeD3D11CreateDevice*` to local `d3d11.dll` (`s_orig_d3d11`) with recursion guard → `System32\d3d11.dll` | Fixes silent EDHM bypass in `HEAD`; fail-open | Must guard `t_d3d11CreateDepth > 0` against loops | Full (works with FG & Phase 17) | Full (`d3d11=n,b` → DXVK) | **P0** | `VERIFIED` + `EXPERIMENTAL` |
| **EDHM Tier-1 Context-Gated VS Fallback** | Allow `VS-only` fallback on paired HUD VS hashes when Pass 35 latched + `DepthWriteMask == ZERO` | Protects 95%+ EDHM themes at zero getter cost | Misses VS-replacing themes; needs frosted exclusion | Full (keeps `FgUiPackPass` HUD clean) | Full | **P0** | `VERIFIED` + `EXPERIMENTAL` |
| **System32-Pinned `nvapi64.dll`** | Load `nvapi64.dll` via `LoadSystemDll` in Phase 17.3 Reflex | Prevents 3Dmigoto `nvapi64.dll` collision | Must validate Reflex interface IDs fail-open | Required for Phase 17.3 Reflex + EDHM | Full (`dxvk-nvapi` in prefix `system32`) | **P0** | `VERIFIED` + `REFERENCE-CODE` |
| **Extended `ChainDxgiDll` + `ReShadeDisableLoadingCheck`** | Set `RESHADE_DISABLE_LOADING_CHECK=1` before `LoadChainedOrSystemDll`; optional auto-discovery + `DXGIDeclareAdapterRemovalSupport` | Unblocks ReShade v5/v6 cleanly in `No-FG`; no loader lock | ReShade inactive while FG `D3D12ProxyPresenter` presents | `No-FG` + Phase 17: Full; `FG`: Safe bypass | Full (`dxgi=n,b` → DXVK) | **P0** | `VERIFIED` + `REFERENCE-CODE` |
| **Module Detection & Phase 17 Conflict Guard** | `EnumProcessModules` / `GetModuleHandleW` + `F5`/`edpe.log` status + Special K Flip/Waitable stand-down | Prevents double-sleep & Special K Flip clashes | Read-only heuristics; cannot force RTSS cap to 0 | Directly enforces Phase 17 single-owner pacing | Adds `MANGOHUD`/`ENABLE_VKBASALT` env check | **P0** | `VERIFIED` + `EXPERIMENTAL` |
| **Structural HUD Classifier (`VIS-04`)** | Blend/depth/RTV/CB state + `renderW/8` blurred `t0` frosted exclusion | Resilient to EDHM & minor Frontier shader churn | False-positive risk on forward transparencies without VS allowlist | Full (`[HUD] StructuralHudMatch=0\|1`) | Full | **P1** | `VERIFIED` + `EXPERIMENTAL` |
| **Read-Only `d3dx.ini` Introspection + `[HUD]` Allowlist + `DEV=1` Capture** | Detect `d3dx.ini`/`ShaderFixes` for diagnostics; `CustomPixelShaders`/`CustomVertexShaders` + Pass 35 logger | Covers VS-replacing themes & simplifies bug reports | Manual for edge-case themes | Full | Full | **P1** | `REFERENCE-CODE` + `EXPERIMENTAL` |
| **Linux `vkBasalt` Recommendation** | Document `ENABLE_VKBASALT=1` as post-DXVK/vkd3d Vulkan post-processing layer | Works in **both `No-FG` and `FG`** with zero DLL collisions | No in-game GUI; limited depth-buffer access | Full (post-FG Vulkan swapchain) | **Native Linux / SteamOS** | **P1 (Docs)** | `REFERENCE-CODE` |
| **ReShade v6 Add-on Bridge (`.addon64`)** | Optional Add-on executing ReShade post-upscale / post-FG via `reshade::api::effect_runtime` | Enables ReShade + depth access during FG on Windows | Requires ReShade Add-on build; ABI maintenance | Full (`No-FG` & `FG`) | Possible under Proton, low priority vs `vkBasalt` | **P2** | `REFERENCE-CODE` + `HYPOTHESIS` |
| **Reverse Chaining (`proxy_d3d11` / ASI `dinput8.dll` / `version.dll` / Special K)** | Load EDPE as secondary DLL instead of `dxgi.dll` | Frees `dxgi.dll` filename | Breaks early DXGI factory hook (`PRES-01`), collides with `src/input_hook.cpp` (`dinput8.dll`), loader-timing races | Breaks `PRES-01` & FG stability | Breaks `WINEDLLOVERRIDES="dxgi=n,b"` | **Rejected** | `VERIFIED` + `REFERENCE-CODE` |

---

## 7. Phased Implementation Plan (`19.1` → `19.4`) & Verification Plan (`EXPERIMENTAL`)

### 7.1 Proposed `edpe.ini` Surface (All Fail-Open Defaults)

```ini
[Proxy]
; Optional chained DXGI wrapper (e.g. ReShade64.dll or dxgi_reshade.dll; empty = disabled)
ChainDxgiDll=
; Automatically set RESHADE_DISABLE_LOADING_CHECK=1 before loading a chained ReShade DLL
ReShadeDisableLoadingCheck=1
; Cooperative local d3d11.dll forwarding for EDHM / 3Dmigoto (Auto | Off | <filename>)
ChainD3D11Dll=Auto
; Opt-in auto-discovery of ReShade64.dll / dxgi_reshade.dll when ChainDxgiDll is empty (0 = Off)
AutoDiscoverProxy=0

[HUD]
; EDHM / 3Dmigoto HUD protection mode (Auto | Force | Off)
EdhmCompatMode=Auto
; Optional VIS-04 structural HUD matching & resolution-independent frosted exclusion (0 | 1)
StructuralHudMatch=1
; Optional comma-separated 64-bit hex shader hash allowlists for custom EDHM themes
CustomPixelShaders=
CustomVertexShaders=
```

### 7.2 Sub-Phases (`19.1` → `19.4`)

1. **Phase 19.1 (`P0`) — Core Proxy Hardening, Self-Chain/Re-Entrancy Guards, Cooperative `d3d11.dll` Forwarding & Module Scanner:**
   - Fix `EdpeCreateDXGIFactory*` re-entrancy (`t_dxgiFactoryDepth > 0` bypasses `resolveBackendDxgi()` and calls `LoadSystemDll(L"dxgi.dll")` directly) and harden `LoadChainedOrSystemDll()` with pre-load canonical path + file-index self-chain detection.
   - Implement `[Proxy] ReShadeDisableLoadingCheck=1` before `LoadChainedOrSystemDll()`, opt-in `[Proxy] AutoDiscoverProxy=0|1`, and fail-open forwarding for `DXGIDeclareAdapterRemovalSupport` (via `LoadSystemDll(L"dxgi.dll")`, returning `DXGI_ERROR_UNSUPPORTED` if absent) and `DXGIGetDebugInterface1` (via `LoadSystemDll(L"dxgi.dll")`, returning `E_NOINTERFACE` if absent) in [`src/dxgi_proxy.cpp`](../src/dxgi_proxy.cpp) / [`src/dxgi_proxy.def`](../src/dxgi_proxy.def).
   - Implement `[Proxy] ChainD3D11Dll=Auto|Off|<path>` in [`src/d3d11_proxy.cpp`](../src/d3d11_proxy.cpp#L545-L735) (promoting `s_orig_d3d11` / `s_orig_d3d11_sc` to file-scope atomics) so outer `D3D11CreateDevice*` calls (`t_d3d11CreateDepth == 0`) forward to local `d3d11.dll` (EDHM/3Dmigoto) while nested calls (`t_d3d11CreateDepth > 0`) resolve `resolveRealSystemD3D11()` cleanly.
   - Introduce isolated `src/mod_compat_logic.h` + `src/mod_compat.h/.cpp` providing `loadSystemNvapi64()` (ready for Phase 17.3 Reflex), runtime module/env scanning (`EDHM/3Dmigoto`, `ReShade`, `Special K`, `RTSS`, `Steam`, `Discord`, `NVIDIA App`, `AMD Adrenalin`, local `nvapi64.dll`, Wine/Proton `MANGOHUD`, `ENABLE_VKBASALT`, `GAMESCOPE_WAYLAND_DISPLAY`, `DXVK_CONFIG`), and pure conflict/stand-down policy rules (Special K Flip/Waitable stand-down, RTSS/Special K pacing warnings).
2. **Phase 19.2 (`P0`) — Single-Source HUD Classifier, `ContextShadowState` DepthWriteMask, EDHM Tier-1 Fallback & Pipeline Guards:**
   - Unify HUD shader matching between `src/context_census.cpp` (`isConfirmedShipCockpitHudPair` / `isPrimaryCockpitHudShaderPair` / `isHudShaderPair`) and `UiLayer::shouldInterceptDraw` (`src/ui_layer.cpp`) into a single pure header `src/edhm_hud_compat.h` (cleaning up orphaned `0xCC5404AECB474CECull`).
   - Extend `ContextShadowState` (`src/context_state_shadow.h`, keeping the header pure without `<d3d11.h>`) with POD `depthWriteZero` computed in `observedOMSetDepthStencilState` (`src/context_census.cpp:16510`: `pDepthStencilState != nullptr` → `GetDesc(&desc)` check for `D3D11_DEPTH_WRITE_MASK_ZERO`; `nullptr` → `false`, matching D3D11 default `D3D11_DEPTH_WRITE_MASK_ALL`) and passed by value (zero per-draw getter locks).
   - Arm Tier-1 Context-Gated VS Fallback via `[HUD] EdhmCompatMode=Auto|Force|Off` (gated on latched Pass 35 HDR HUD phase + `depthWriteZero` + `isFrostedBackdrop` / `isDarkenBlend` exclusions, rejecting `0xB12F7A618E1BDE98` and non-hologram world draws).
   - Wire one-shot runtime conflict logging (zero hot-path overhead) in `dxgi_observer.cpp` / `fg_integration.cpp` when FG pauses chained ReShade or coexists with Special K / RTSS.
3. **Phase 19.3 (`P1`) — `VIS-04` Structural HUD Matcher, `d3dx.ini` Introspection & Custom Shader Allowlists:**
   - Add resolution-independent frosted-backdrop `t0` size check (`renderW/8 × renderH/8 ± 2 px`) alongside `isFrostedBackdropPixelShader()` and state-based structural HUD matching (`[HUD] StructuralHudMatch=1`).
   - Add `[HUD] CustomPixelShaders` / `CustomVertexShaders` comma-separated 64-bit hex allowlists in `src/config.h` + `src/edhm_hud_compat.h`.
   - Add read-only `d3dx.ini` / `ShaderFixes/` introspection (detecting `[System] proxy_d3d11` loop risks & active `[ShaderOverride*]` counts without modifying user files) and `DEV=1` one-shot unmatched Pass 35 shader logging.
4. **Phase 19.4 (`P1`) — Ecosystem Diagnostics UI (`F5` & `edpe.log`), Log Parser Integration & Linux/Proton Docs:**
   - Emit `--- Mod Ecosystem ---` in `edpe.log` once after device/swapchain init and extend `.github/scripts/parse_issue_logs.py` (+ `test_parse_issue_logs.py`) to parse it (raising the session log scan cap from `300` to `800` lines so `observedCreateSamplerState` logs cannot push the block past the scan window).
   - Surface compact **Mod Ecosystem** badges/warnings in `F5 -> Debug` (always visible) and EDHM HUD compatibility controls in `F5 -> HUD & Visuals`.
   - Document Windows & Linux/Proton multi-mod workflows (`WINEDLLOVERRIDES="dxgi,d3d11,d3dcompiler_47=n,b"`, `DXVK_CONFIG` AMD FSR4 vendor spoof note, `vkBasalt`, `MangoHud` layer order) in `README.md`, `STATUS.md`, and `PLAN.md`.
   - *Future P2 Research (Out of Repo Scope — requires external ReShade v6 SDK):* Optional `.addon64` companion using `reshade::api::effect_runtime` to run ReShade post-upscale / post-FG alongside `D3D12ProxyPresenter`.

### 7.3 Automated & In-Game Verification Plan (`EXPERIMENTAL`)

1. **Automated CTest Unit Tests:**
   - `tests/proxy_chaining_test.cpp`: Verify `[Proxy]` parsing (`ChainDxgiDll`, `ReShadeDisableLoadingCheck`, `ChainD3D11Dll`, `AutoDiscoverProxy`), missing/invalid DLL fail-open, self-load rejection, and `t_d3d11CreateDepth` recursion guard.
   - `tests/edhm_hud_compat_test.cpp`: Mutate `psHash` across the 21 paired VS hashes in `UiLayer::shouldInterceptDraw` / `isHudShaderPair` and assert Tier-1 intercepts **only** when Pass 35 HUD phase is latched + `DepthWriteMask == ZERO`, while rejecting `0xB12F7A618E1BDE98`, non-hologram world draws, and frosted backdrops.
   - `tests/mod_ecosystem_diag_test.cpp`: Verify `--- Mod Ecosystem ---` log formatting parses cleanly with `.github/scripts/parse_issue_logs.py` (`python3 .github/scripts/test_parse_issue_logs.py`).
2. **Real-World Stack Matrix (Windows 10/11 & Linux/Proton):**
   - **Test A (`EDPE dxgi.dll` + `EDHM-UI d3d11.dll`, `No-FG` & `FG`):** Verify EDHM actually loads (cockpit recolor visible!), radar/panels/holograms stay razor-sharp at DLSS/FSR `Performance` (50% scale) with zero FG ghosting, and frosted backdrops show zero Issue #34 dark boxes at 1080p/1440p/4K/ultrawide.
   - **Test B (`EDPE` + `EDHM` + Phase 17.3 NVAPI Reflex):** Verify local 3Dmigoto `nvapi64.dll` does not break `NvAPI_D3D_SetSleepMode` / `NvAPI_D3D_GetLatency`.
   - **Test C (`EDPE dxgi.dll` → `ReShade64.dll`, `No-FG` + `D3D11FlipModel=1`):** Verify `ReShadeDisableLoadingCheck=1` initializes ReShade v6 cleanly, `Home` + `F5` coexist without input lockups, `Alt+Enter` resize stays crash-free, and toggling FG On/Off cleanly pauses and resumes ReShade without crashing.
   - **Test D (`EDPE` + `RTSS` / `Special K` + `Steam` / `Discord`):** Verify `F5` / `edpe.log` flags active injectors, Special K Flip stand-down prevents swapchain creation errors, and disabling RTSS FPS cap restores flat Phase 17 frametimes.
   - **Test E (`Linux / Proton` — `EDPE` + `EDHM` + `vkBasalt` + `MangoHud` + `Gamescope`):** Verify `WINEDLLOVERRIDES="dxgi,d3d11,d3dcompiler_47=n,b"`, clean `vkBasalt` post-processing in both `No-FG` and `FG`, non-sharpened MangoHud text, and `EDPE_FgOverlay` visibility under Gamescope.
