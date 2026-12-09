# EDPE Motion Vector & Dynamic Object Tracking Pipeline

**Date:** 2026-11-28  
**Scope:** Compute `MotionPass`, `WeaponMotionTracker`, `CelestialMotionTracker`, `StationMotionTracker`, `ResidualFlowPass`, and `MotionClassDebugPass`  
**Implementation:** [`src/motion_pass.h`](../src/motion_pass.h), [`src/motion_pass.cpp`](../src/motion_pass.cpp), [`src/motion_shader.h`](../src/motion_shader.h), [`src/weapon_motion.h`](../src/weapon_motion.h), [`src/weapon_motion.cpp`](../src/weapon_motion.cpp), [`src/celestial_motion.h`](../src/celestial_motion.h), [`src/celestial_motion.cpp`](../src/celestial_motion.cpp), [`src/station_motion.h`](../src/station_motion.h), [`src/station_motion.cpp`](../src/station_motion.cpp), [`src/residual_flow_pass.h`](../src/residual_flow_pass.h), [`src/residual_flow_pass.cpp`](../src/residual_flow_pass.cpp), [`src/residual_flow_shader.h`](../src/residual_flow_shader.h), [`src/motion_class_debug_pass.h`](../src/motion_class_debug_pass.h), [`src/motion_class_debug_pass.cpp`](../src/motion_class_debug_pass.cpp)  
**Tests:** `motion_gpu`, `motion_stage2`, `station_motion`, `residual_flow`, `taa_motion_ghosting`  
**Status:** `VERIFIED` (Implemented & tested; shared across NVIDIA DLSS/DLAA, AMD FSR 3.1.2, TAAv2, and Frame Generation).

---

## 1. Pipeline Architecture

EDPE's motion subsystem evolved from the early VS/PS camera-depth prototype (`docs/motion-vector-prototype.md`) into a **multi-source, compute-driven motion and classification pipeline** that handles static world geometry, skybox rotation at infinity, cockpit interiors, first-person on-foot weapons/tools, supercruise celestial bodies, rotating starports, and residual unvectored moving objects (NPCs, ships, SRVs, animated parts).

```mermaid
flowchart TD
    subgraph Sources["Per-Frame Object & Camera Sources"]
        Cam["CB0 Camera Now / Prev<br/>+ Reversed-Z Depth & Stencil"]
        Weap["WeaponMotionTracker<br/>(D3D11 Stream-Output, 24 MiB Pool)<br/>-> WeaponMotion (R16G16B16A16F)"]
        Cel["CelestialMotionTracker<br/>(Status.json Supercruise + VS 0x72BDD292)<br/>-> CelestialRecord[16]"]
        Stat["StationMotionTracker<br/>(336B t33 Instance Pool Rigid Solver)<br/>-> CelestialRecord"]
        Emis["Emissive RTV3 + HoloMask"]
    end

    Cam --> TileCS["cs_cockpit_tiles (16x16)<br/>Cockpit Stencil 0x80 Tile Pass"]
    Weap --> TileCS

    Cam --> MP["MotionPass Compute (8x8)"]
    Weap --> MP
    Cel --> MP
    Stat --> MP
    TileCS --> MP
    Emis --> MP

    MP --> OutMV["OutMotion (R16G16_FLOAT)<br/>prev - cur render px, +Y down"]
    MP --> OutD["OutDepth (R32_FLOAT)<br/>Canonical Reversed-Z (world near)"]
    MP --> OutC["OutClass (R8_UINT)<br/>MotionPixelClass (0..7)"]
    MP --> OutR["OutReactive (R8_UNORM)<br/>Disocclusion / Emissive Reactive Mask"]

    OutMV --> RFlow["ResidualFlowPass (Optional, [Motion] ResidualFlow=1, TAAv2/FSR only)<br/>5-Pass Sparse Coarse-to-Fine Optical Flow"]
    OutD --> RFlow
    OutC --> RFlow
    RFlow --> FinalMV["Refined OutMotion (R16G16_FLOAT)<br/>-> FSR / TAAv2 / FG (Bypassed on DLSS)"]
    OutC --> MCDebug["MotionClassDebugPass (DEV=1)<br/>8-Class Overlay + GPU Histogram"]
```

---

## 2. Upgraded Compute `MotionPass` (`src/motion_pass.h/.cpp`, `src/motion_shader.h`)

`MotionPass` executes `[numthreads(8, 8, 1)]` compute shaders inside an isolated `ID3DDeviceContextState` and produces up to **four** render-resolution textures:

| Output | Register | Format | Semantics |
| :--- | :---: | :--- | :--- |
| **`OutMotion`** | `u0` | `DXGI_FORMAT_R16G16_FLOAT` | Current-to-previous displacement (`prev - cur`) in render pixels, `+Y` down, unjittered, clamped to FP16-safe `[-65504, +65504]`. |
| **`OutDepth`** | `u1` | `DXGI_FORMAT_R32_FLOAT` | Canonical reversed-Z depth rescaled to world near-plane scale (`depthB = 0.025`), unifying world and viewmodel depth domains. |
| **`OutClass`** | `u2` | `DXGI_FORMAT_R8_UINT` | Per-pixel semantic `MotionPixelClass` (consumed by TAAv2, `ResidualFlowPass`, and `MotionClassDebugPass`). |
| **`OutReactive`** | `u3` | `DXGI_FORMAT_R8_UNORM` | Combined disocclusion + emissive reactive mask (scaled by `emissiveReactiveScale`, default `0.85`, configurable via `[Motion] EmissiveReactiveScale`). |

### `MotionPixelClass` Enumeration (`src/motion_pass.h`)
| Value | Name | Meaning |
| :---: | :--- | :--- |
| `0` | `Sky` | Far/skybox pixel (`rawDepth <= 1e-6`); analytical rotational motion at infinity prevents star erasure during ship maneuvers. |
| `1` | `World` | Standard rigid 3D world geometry reprojected from camera + reversed-Z depth. |
| `2` | `CockpitStatic` | Cockpit geometry (stencil `0x80` / tile-validated via `cs_cockpit_tiles`) protected from false translation/parallax drift. |
| `3` | `Disoccluded` | Newly uncovered background pixel detected via `prevSceneDepth` consistency check. |
| `4` | `Weapon` | First-person on-foot weapon/tool viewmodel (stencil `0x10`) sourced from `WeaponMotionTracker`. |
| `5` | `Celestial` | Supercruise planet or rotating station pixel matched against `StructuredBuffer<CelestialRecord>`. |
| `6` | `OffscreenFG` | Foreground pixel whose reprojected previous-frame coordinate lies outside screen bounds. |
| `7` | `Reset` | History-reset frame (`reset == true`). |

### Wine/Proton Compatibility
`kMotionShader` defines `#define isfinite(x) (abs(x) <= 3.402823e38)` because `vkd3d-shader` under Wine/Proton lacks SM4 `isfinite` support.

---

## 3. First-Person Viewmodel Motion (`WeaponMotionTracker`, `src/weapon_motion.h/.cpp`)

On-foot weapons and tools render in a separate viewmodel sub-pass (`depthB = 0.0675 m` in hip-fire, `0.025 m` in ADS) with independent animation relative to the world camera.

- **Pure D3D11 Stream-Output Capture:** Intercepts opaque, depth-writing `DrawIndexed` / `DrawIndexedInstanced` calls carrying stencil bit `0x10` (`kWeaponStencilBit`, excluding `0x80` cockpit/parked vehicle bits when on-foot). Uses lazily cached `D3D11_SO_NO_RASTERIZED_STREAM` Geometry Shaders (`soGsCache_`) to capture post-VS clip positions into a **double-buffered 24 MiB bounded SO pool** (`kWeaponSoPoolBytes`, max `250,000` vertices per draw, accounting for `TRIANGLESTRIP -> TRIANGLELIST` expansion `(indexCount - 2) * 3`) without touching the G-buffer.
- **Cross-Frame Matching (`WeaponDrawIdentity`):** Matches draws between frames via `{boneBase, signature & 0xFF00FFFFu, indexCount, instanceCount}` — masking out the volatile per-frame pool slot byte `0x00FF0000`.
- **Canonical Depth & Unjittering:** Rescales reversed-Z weapon depth from `weaponNear` (`0.0675 m`) to `worldNear` (`0.025 m`) via `rawDepth * (worldNear / weaponNear)` and strips jitter phase delta (`mv += jitterNow - jitterPrev`) when `viewmodelJittered` is true.
- **Output:** Rasterizes matched draws into `WeaponMotion` (`DXGI_FORMAT_R16G16B16A16_FLOAT`) for `MotionPass` consumption.

---

## 4. Supercruise Celestial Motion (`CelestialMotionTracker`, `src/celestial_motion.h/.cpp`)

In Supercruise, planetary bodies move rapidly relative to the ship's floating-origin camera frame without matching standard rigid world camera translation.

- **Supercruise Gate:** Polls Elite Dangerous's `Status.json` non-blockingly (throttled + file write-time check) for `Flags` bit 4 (`0x10`, `kStatusFlagSupercruise`).
- **Body Tracking:** Tracks planetary patch draws (`kCelestialPatchVsHash45 = 0xE409CC47AB266661ull` on Odyssey 4.5+ / build 337337; legacy `kCelestialPatchVsHash = 0x72BDD292154158ADull`), computes the view-space relative transform `cur -> prev` (`R_rel = R_prev * R_cur^T`, `t_rel = t_prev - R_rel * t_cur`) plus screen AABB (with `3.0 px` slack) and depth/radial spans.
- **GPU Upload:** Uploads up to `kMaxCelestialBodies = 16` 96-byte `CelestialRecord` entries into a `StructuredBuffer<CelestialRecord>` (`t4` in `MotionPass`).

---

## 5. Rotating Station Rigid-Body Motion (`StationMotionTracker`, `src/station_motion.h/.cpp`)

Coriolis, Orbis, and Ocellus stations rotate continuously around their docking axis while the player approaches or docks.

- **Instance Pool Extraction:** Reads Cobra's 336-byte-stride `t33` instance pool (`kInstancePoolStrideBytes = 336`, `64..32768` records), filtering rigid-body instances (`boneBase == 0`).
- **Pose Decoding & Hashing:** Unpacks Cobra's `4 × unorm16` quaternion at bytes `8..15` (`unpackInstanceQuat`), extracts world position at bytes `16..27`, and computes an FNV-1a invariant signature over scale + bytes `56..287` (16-byte stride).
- **Rigid-Body Cluster Solver:** Matches instances across frames and solves for the station's rigid rotation/translation (`deltaR`, `deltaT`, requiring `>= 12` cluster inliers, spatial span `>= 40 m`, rotation `0.004°..4.0°/frame`, depth `>= 8.0 m`).
- **Unified GPU Consumption:** Composes `M_view = V_prev * D_station * V_now^-1` into a standard `CelestialRecord` (`buildStationMotionRecord`) so `MotionPass` handles rotating stations through the exact same `t4` `StructuredBuffer<CelestialRecord>` path as supercruise planets.

---

## 6. Sparse Coarse-to-Fine Residual Optical Flow (`ResidualFlowPass`, `src/residual_flow_pass.h/.cpp`, `src/residual_flow_shader.h`)

To reduce ghosting on moving unvectored world objects (other ships, SRVs, on-foot NPCs, animated station rings) on **Modded TAA (TAAv2) and AMD FSR 3.1.2**, EDPE includes an opt-in 5-pass compute residual optical flow stage (`[Motion] ResidualFlow=0` by default; bypassed on NVIDIA DLSS and classic TAA because DLSS Transformer resolves dynamic object motion natively):

1. **`cs_rflow_pyr0` (Quarter-Res `qW × qH`, `R16G16B16A16_FLOAT`):** Downsamples 4×4 render pixels using Karis tone-mapped luminance (`meanY`, `maxY - minY`, representative depth, eligibility flag). Strictly excludes `Sky`, `CockpitStatic`, `Weapon`, and `Reset` classes.
2. **`cs_rflow_pyr1` (Eighth-Res `eW × eH`, `R16G16B16A16_FLOAT`):** Builds the second pyramid level from `lumaQTex_`.
3. **`cs_rflow_coarse` (Eighth-Res, `R16G16B16A16_FLOAT`):** Coarse block-matching search seeded by camera+depth base motion vectors.
4. **`cs_rflow_refine` (Quarter-Res, `R16G16B16A16_FLOAT`):** Confidence-gated local refinement.
5. **`cs_rflow_apply` (Full Render-Res, `R16G16_FLOAT`):** Blends only high-confidence residual vectors onto `baseMotionSrv` while leaving sky, static cockpit, weapons, flat surfaces, and stationary sub-pixel lines untouched.

---

## 7. Motion Class Debug View (`MotionClassDebugPass`, `src/motion_class_debug_pass.h/.cpp`)

In Developer Mode (`DEV=1`), `MotionClassDebugPass` overlays `OutClass` (`R8_UINT`) with an 8-color legend over the dimmed scene (`opacity = 0.65`) and dispatches a companion compute histogram (`histShader_`) with double-buffered non-blocking staging readback (`MotionClassStats`) to report exact per-class pixel percentages in the UI.
