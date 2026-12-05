# EDPE Native D3D11 TAAv2 Architecture

**Date:** 2026-11-28  
**Scope:** Native Direct3D 11 Temporal Anti-Aliasing & Super Resolution (`TaaPass` / `TaaUpscalerBackend`, branch `feat/TAAv2`)  
**Implementation:** [`src/taa_pass.h`](../src/taa_pass.h), [`src/taa_pass.cpp`](../src/taa_pass.cpp), [`src/taa_shader.h`](../src/taa_shader.h), [`src/upscaler_backend.cpp`](../src/upscaler_backend.cpp)  
**Tests:** [`tests/taa_motion_ghosting_test.cpp`](../tests/taa_motion_ghosting_test.cpp), [`tests/upscaler_dejitter_test.cpp`](../tests/upscaler_dejitter_test.cpp), [`tests/residual_flow_test.cpp`](../tests/residual_flow_test.cpp)  
**Status:** `VERIFIED` (Implemented & unit/GPU tested; vendor-independent fallback and primary native D3D11 reconstruction backend).

---

## 1. Overview & Design Goals

EDPE TAAv2 replaces the earlier single-pass VS/PS TAA prototype with a **multi-pass Direct3D 11 Compute Shader (`cs_5_0`) pipeline** that shares EDPE's vendor-neutral temporal inputs (`TemporalFrameInputs`) and consumes the full semantic outputs of the upgraded compute `MotionPass` (`OutMotion`, `OutDepth`, `OutClass`, `OutReactive`) as well as optional `ResidualFlowPass` refined motion vectors.

Key architectural invariants (`VERIFIED` in `src/taa_pass.h/.cpp` and `src/taa_shader.h`):
1. **Strict History-Loop Isolation:** Temporal history (`historyTexture_[2]`, `DXGI_FORMAT_R16G16B16A16_FLOAT`) is **never mutated** by post-sharpening (`PostRCAS`) or diagnostic visualizations (`DebugView`). `latestOutputTexture()` always exposes the pristine temporal history, while `latestDisplayTexture()` exposes the post-processed or debug surface.
2. **State Isolation:** In-game, `TaaPass` executes inside `tryTemporalUpscale`'s `ScopedD3D11PipelineState` (`callerRestoresState = true`). Standalone callers can pass `callerRestoresState = false` so `TaaPass::render()` saves and restores OM RTVs/DSV, VS/PS/GS/HS/DS/CS, CB, SRV, UAV, Samplers, IA, RS, Blend, and Depth-Stencil state manually (`SwapDeviceContextState` is never used mid-frame because it strips D3D11 context vtable hooks).
3. **Wine / Proton Shader Hygiene:** Shaders are compiled with `D3DCOMPILE_OPTIMIZATION_LEVEL1` under Wine/Proton (`D3DCOMPILE_OPTIMIZATION_LEVEL3` on native Windows) to avoid `vkd3d-shader` / DXVK optimizer miscompilations.
4. **Adaptive Halton Period & Sampler Guard:** `TaaUpscalerBackend::recommendedJitterPhaseCount()` scales from a **16-phase base** according to the render-to-output ratio (`computeEffectiveJitterPhaseCount(..., 16u)`). In `SamplerBiasManager`, native 1.0x TAA clamps `MipLODBias >= -0.25` to prevent grazing-angle mip aliasing and optionally forces 16x anisotropic filtering (`[TAA] ForceAniso16x=1`).

---

## 2. Multi-Pass Compute Pipeline

```mermaid
flowchart TD
    In["TemporalFrameInputs<br/>Color, Depth, PrevDepth, Motion, MotionClass, ReactiveMask"] --> P1["Pass 1: cs_taa_prepass<br/>(Render Res, 8x8)<br/>3x3 Closest-Depth MV Dilation,<br/>Plane-Predicted Disocclusion, Thin-Feature"]
    P1 --> PreTex["prepassTex_[2]<br/>R16G16B16A16_FLOAT"]
    PreTex --> P15["Pass 1.5: cs_taa_patch_div<br/>(Quarter Res, 8x8)<br/>Unvectored-Motion Patch Divergence"]
    P15 --> PatchTex["patchDivTex_<br/>R16G16_FLOAT"]
    PreTex --> P2["Pass 2: cs_taa_resolve<br/>(Output Res, 8x8)<br/>Temporal Resolve + Aux History"]
    PatchTex --> P2
    HistPrev["historyTexture_[read] + historyAuxTex_[read]<br/>R16G16B16A16_FLOAT"] --> P2
    P2 --> HistNext["historyTexture_[write] + historyAuxTex_[write]"]
    HistNext --> P3{"PostRCAS / DebugView?<br/>(Outside History Loop)"}
    P3 -- "Zero-copy UAV mode" --> PostCS["Pass 3: cs_taa_post_rcas / cs_taa_debug<br/>-> postTex_"]
    P3 -- "RTV Blit mode" --> BlitPS["ps_taa_blit<br/>(Inline Post-RCAS or DebugView)"]
```

### Pass 1 — Prepass (`cs_taa_prepass`, `kTaaPrepassShader`)
- **Dispatch:** `(renderWidth + 7) / 8` × `(renderHeight + 7) / 8` (`[numthreads(8, 8, 1)]`).
- **Inputs:** `g_CurrColor (t0)`, `g_CurrDepth (t1)`, `g_PrevDepth (t2)`, `g_MotionVectors (t3)`, `g_MotionClass (t4)`, `g_ReactiveMask (t5)`.
- **Constant Buffer (`TaaPrepassCB`):** `renderRes`, `jitterParams` (curr & prev pixel jitter), `depthParams` (`depthB`, `invScaleX`, `invScaleY`, `effectiveHdr`), `camRelRow2` (`R_prev^T_row2 * R_now` and `dot(R_prev_col2, t_now - t_prev)` for camera-relative plane-predicted depth comparison), and `flags` bitmask (`hasPrevDepth`, `hasClass`, `hasReactive`, `hasMotion`, `hasDepth`, `hasRelCamZ`).
- **Output (`prepassTex_[2]`, `DXGI_FORMAT_R16G16B16A16_FLOAT`):**
  - `RG`: Closest-depth 3×3 dilated motion vector in UV space (`prev - curr`, cockpit protected).
  - `B`: Plane-predicted depth disocclusion confidence `[0..1]`.
  - `A`: Thin-feature candidate weight `[0..1]`.

### Pass 1.5 — Unvectored-Motion Patch Divergence (`cs_taa_patch_div`, `kTaaPatchDivShader`)
- **Dispatch:** Quarter-resolution (`(patchWidth_ + 7) / 8` × `(patchHeight_ + 7) / 8`, `[numthreads(8, 8, 1)]`).
- **Output (`patchDivTex_`, `DXGI_FORMAT_R16G16_FLOAT`):** Measures local temporal divergence across patches so moving unvectored geometry (not covered by camera+depth or residual flow) relaxes history clamping without blurring static surfaces.

### Pass 2 — Temporal Resolve (`cs_taa_resolve`, `kTaaResolveShader`)
- **Dispatch:** Output resolution (`(width + 7) / 8` × `(height + 7) / 8`, `[numthreads(8, 8, 1)]`).
- **Outputs (Ping-Ponged):**
  - `historyTexture_[2]` (`DXGI_FORMAT_R16G16B16A16_FLOAT`): Temporally accumulated reconstructed color.
  - `historyAuxTex_[2]`: Auxiliary per-pixel temporal state (luma instability, thin-feature lock, effective sample count).
- **Mechanics:** Combines dilated UV motion vectors, disocclusion, patch divergence, `MotionPixelClass`, `ReactiveMask`, and configurable variance-clipping bounds (`baseGamma`, `lockMaxGamma`, `minAlpha`, `maxAlpha`).

### Pass 3 — Instability-Aware Post-RCAS & Debug Views (`cs_taa_post_rcas`, `cs_taa_debug`, `ps_taa_blit`)
- **Strictly Outside the History Loop:** Post-sharpening never feeds back into `historyTexture_`, preventing multi-frame ringing accumulation.
- **Optimization:** When writing to an RTV (`!zeroCopyPingPong`), `PostRCAS` is folded directly into `ps_taa_blit` to avoid an extra full-screen dispatch. In zero-copy UAV mode, `cs_taa_post_rcas` / `cs_taa_debug` writes to `postTex_`.
- **Read-Only Debug Views (`[TAA] DebugView`, `DEV=1`):**
  - `0` — Off (normal output)
  - `1` — Disocclusion
  - `2` — Thin-Feature Lock
  - `3` — Luma Instability
  - `4` — Sample Count

---

## 3. Configuration (`edpe.ini` `[TAA]` & `TaaSettings`)

| `edpe.ini` Key | `TaaSettings` Field | Default | Description |
| :--- | :--- | :---: | :--- |
| `[TAA] MinAlpha` | `minAlpha` | `0.045` | Minimum current-frame blend weight for stationary/converged pixels. |
| `[TAA] MaxAlpha` | `maxAlpha` | `0.25` | Maximum current-frame blend weight under motion/divergence. |
| `[TAA] BaseGamma` | `baseGamma` | `1.25` | Baseline YCoCg variance-clipping box width. |
| `[TAA] LockMaxGamma` | `lockMaxGamma` | `2.25` | Expanded variance box width for locked thin features. |
| `[TAA] RcasSharpness` | `rcasSharpness` | `0.30` | Instability-aware Post-RCAS sharpening strength (outside history loop). |
| `[TAA] ForceAniso16x` | *(via `SamplerBiasManager`)* | `1` | Upgrades eligible linear/anisotropic game samplers to 16× anisotropic filtering when TAA is active. |
| `[TAA] DebugView` | `debugView` | `0` | Diagnostic overlay mode (`0..4`, gated behind `DEV=1`). |

---

## 4. Resource Summary

| Resource | Resolution | Format | Role |
| :--- | :--- | :--- | :--- |
| `prepassTex_[2]` | Render | `R16G16B16A16_FLOAT` | Ping-ponged dilated MV (`RG`), disocclusion (`B`), thin-feature (`A`) |
| `patchDivTex_` | Quarter Render | `R16G16_FLOAT` | Unvectored-motion patch divergence |
| `prevDepthTex_` | Render | `R32_FLOAT` | Internal previous-frame depth fallback when caller omits `prevDepthSrv` |
| `historyTexture_[2]` | Output | `R16G16B16A16_FLOAT` | Ping-ponged pristine temporal color history |
| `historyAuxTex_[2]` | Output | `R16G16B16A16_FLOAT` | Ping-ponged temporal metadata (instability, lock, sample count) |
| `postTex_` | Output | Matches history | Non-feedback Post-RCAS or DebugView display buffer |
