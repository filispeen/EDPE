Pre-lighting Geometric Specular AA before Pass 23 deferred lighting with (1 - F0) reflectivity scaling

### Features & Improvements

- Added opt-in pre-lighting Geometric Specular AA (`[GBuffer] GeometricSpecularAA=0` by default, `SpecularAaStrength=0.16`, configurable in `Upscaling & FPS -> Upscaler & Image Quality`) that filters high-frequency screen-space normal variance into `RTV0.r` roughness once per frame immediately before Pass 23 deferred lighting (`CS-DefLight` / `RTV-DefLight`, after Pass 09 world, Pass 10 cockpit, and Pass 13 decals complete) with current-frame `DSV #2` depth-edge gating, `(1 - F0)` reflectivity scaling from `RTV2`, direct UAV output write when unbound and UAV-capable (skipping the scratch + `CopyResource` write-back), and Wine/Proton (`vkd3d-shader`) compliance ([**41f713f**](https://github.com/filispeen/EDPE/commit/41f713f556465cac6af190a917e84edf673a3449)).
- Added the read-only `GBufferTracker` (`RTV0..2` + `DSV #2`) latcher and unit test suites (`specular_aa_pass_test`, `gbuffer_inputs_test`).

### Thanks

- `@_r3t4rd3d_` (from Discord server): proposed Geometric Specular AA (Tokuyoshi & Kaplanyan JCGT 2021), diagnosed the roughness curve and reflective-edge `(1 - F0)` scaling, and tested/verified the `specular-aa-r2` build in-game under Linux/Proton.