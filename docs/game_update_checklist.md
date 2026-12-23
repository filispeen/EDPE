# Updating EDPE after an Elite Dangerous patch

An Elite Dangerous patch can change the `EliteDangerous64.exe` binary, constant buffer sizes, and compiled DXBC shaders. This guide lists the verification order and every file, constant, and test to update when a new game build ships.

## Quick diagnostics after a patch

Launch the game with the current EDPE build and inspect `edpe.log`. The most common signs of a build mismatch show up right on the loading screen and main menu:

- `EDPE: RvaResolver PE stamp=0x... imageSize=0x... pdataEntries=...` confirms direct PE32+ `.pdata` indexing is active (`[Diagnostics] RuntimeRvaScan=1` by default).
- `EDPE: Cobra view-constant refresh resolved via tier=...` confirms automatic Tier 0-3 resolution (`edpe_rva_cache.ini` stores hints keyed by `TimeDateStamp`/`SizeOfImage`/`SchemaVersion=1`).
- `EDPE [StationOpt]: resolved 8/8 hooks via tier=...` confirms all 8 hooks resolved with strict `matches == 1` and `r1/r2/r3` spread `<= 0x2000`.
- `Cobra view-constant refresh stand-down` means the camera refresh function changed ABI/bytes or became ambiguous (`matches >= 2`); D3D11 CB fallback activates automatically.
- Missing camera detection or shifted motion vectors point to a change in `cb1` byte width or row layout.
- `LoadingMeshReplacer indexCount=... shader tag mismatch` indicates new DXBC digests for the loading screen hologram shaders.
- `EDPE [StationOpt]: stand-down` means at least one of the 8 hooks failed uniqueness (`0` or `>= 2`), body witnesses, or the `r1/r2/r3` cluster spread check (all-or-nothing, 0 bytes patched).
- Missing HUD transparency, artifacts on 3D holograms, broken ESC menu detection, or smeared NPCs point to changed FNV-1a-64 shader hashes.

After a minor hotfix, most launches self-heal via Tier 2 (`±256 KB` window) or Tier 3 (full `.pdata` scan) and persist the verified hints to `edpe_rva_cache.ini`. Set `[Diagnostics] RuntimeRvaScan=0` in `edpe.ini` to restrict matching to built-in Tier 1 build profiles during debugging. For a major engine patch that changes ABI or prologues, re-run `python tools/extract_hook_signatures.py "<path/to/EliteDangerous64.exe>"` to regenerate and verify `matches == 1` for all 9 `MaskedPattern`s.

For exact verification, take two RenderDoc captures with Frame Generation turned off: one in live flight or docked in a station cockpit, and one on the loading screen (both ship and Commander). If hook addresses changed, open the new `EliteDangerous64.exe` in Ghidra and diff the target functions against the previous build. You can also cross-check shader hash remaps against `characterecho-sean/ed-unofficial-patch` if a remap table for the new build has already been published.

## 1. Scene constant buffer layout (`cb1`)

In RenderDoc, check the `ByteWidth` of the main scene constant buffer `cb1` (5376 bytes or 336 `float4` rows in `<= 4.4`; 5360 bytes or 335 `float4` rows in 4.5.x builds `337337` / `337574` / `337764`). Check the `cb1` row indices for the projection matrix, render origin, rotation matrix, and viewport size.

| `SceneCbLayout` field | Index in `<= 4.4` (5376 B) | Index in `4.5+` (5360 B) | Purpose |
| --- | --- | --- | --- |
| `camWord` | `932` (`cb1[233..235]`) | `928` (`cb1[232..234]`) or `932` | Camera matrix (auto-detected at runtime) |
| `uv2ViewWord` | `948` (`cb1[237..240]`) | `944` (`cb1[236..239]`) or `948` | UV to view-space transform |
| `camPosWord` | `964` (`cb1[241]`) | `960` (`cb1[240]`) or `964` | Camera position |
| `projWord` | `1080` (`cb1[270..273]`) | `1076` (`cb1[269..272]`) | Projection matrix |
| `originWord` | `1100` (`cb1[275]`) | `1096` (`cb1[274]`) | Render origin |
| `rotWord` | `1108` (`cb1[277..279]`) | `1104` (`cb1[276..278]`) | Rotation matrix |
| `vpWidthWord` / `vpHeightWord` | `1328` / `1329` (`cb1[332].xy`) | `1324` / `1325` (`cb1[331].xy`) | Render target dimensions |

If the `cb1` size or offsets changed, update these files:

- `src/elite_camera.h`: add a new `kSceneCbBytes*` constant and extend `isSceneCbByteWidth()`, `resolveSceneCbLayout()`, and `hasMatchingEliteCb1CameraPosition()`.
- `src/cb_map_bounce.h`: add the new `byteWidth` to the constant buffer filter (around line 103).
- `src/motion_pass.cpp`: verify that `MotionPass::renderGpuCameras()` accepts the new buffer through `edpe::isSceneCbByteWidth()`.
- `src/context_census.cpp`: check `cam@928/932` auto-detection, `cb1` field reads, and the built-in AA check.
- `src/dxbc_fanout.h`: update the DXBC matchers for the `cb1` screen-size (`cb1[331]` / `cb1[332]`) and projection matrix (`cb1[269..273]` / `cb1[270..274]`) register slots.
- `src/loading_mesh.cpp`: if `originWord` shifted, update the `gCb1[...].xyz` read in `kLoadingMeshVsHlsl` and the matching `cbData.params[1]` flag.

## 2. Cobra camera hook (`EliteDangerous64.exe`)

To inject subpixel jitter, EDPE hooks the view-constant refresh function in `EliteDangerous64.exe`. In `<= 4.4`, that entry sat at RVA `0x05921F0` (camera pointer in `RCX`); in 4.5.x (camera pointer in `R8`), it moved to `0x0594B10` (build `337337`), `0x0594BB0` (build `337574`), and `0x0594B70` (build `337764`, current primary).

All candidate addresses and checks live in `src/cobra_camera_inject.h`. After a game update, verify four things in Ghidra:

1. Find the new RVA of the view-constant refresh function and add it as the primary candidate (`kViewConstRefreshEntryRva*`), keeping older RVAs as fallbacks.
2. Confirm which register carries the camera struct pointer (`RCX`, `R8`, or another register).
3. Verify the internal camera struct offsets checked by `verifyRefreshFunctionBytes()`: dirty flags (`+0x250`), off-axis frustum shift bounds (`+0x260`), and camera bound witnesses (`+0x28C`, `+0x290`, `+0x228`, `+0x22C`, `+0x264`).
4. Check for MSVC shrink-wrapping. When the prologue sits in a separate `.pdata` chunk marked with `UNW_FLAG_CHAININFO`, `resolveChainedFunctionSpan()` merges up to 16 contiguous chunks within 4096 bytes. If `edpe.log` still rejects the candidate, read the `exact`, `pdata`, `scan`, `pro`, `flags`, and `bounds` fields printed in the rejection line.

## 3. Shader hashes (FNV-1a-64 and DXBC digest)

Any shift in `cb1` forces the game's shader compiler to recompile every shader that reads past the shifted row. In 4.5.0.0, that changed 52 FNV-1a-64 hashes (`EdpeShaderHash` in `src/shader_probe.h`) and two 16-byte loading-screen hologram DXBC digests. Always keep legacy hashes alongside the new build hashes so older builds and captures still work.

| File | Functions and tables | What they match |
| --- | --- | --- |
| `src/ui_layer.cpp` | `UiLayer::shouldInterceptDraw()` | Cockpit HUD, frosted backdrops, holo billboards, HDR/LDR UI |
| `src/context_census.cpp` | `isConfirmedShipCockpitHudPair()`, `isPrimaryCockpitHudShaderPair()`, `isHudShaderPair()`, `isGlassShaderPair()`, `isCandidateHudGlassOrStencilVs()`, `replayHudDraw()`, `observeHudDrawImpl()`, `observePostHudDrawAndTonemap()` | Cockpit HUD, canopy glass, orbit lines, space dust, supercruise bars, stencil writer, ESC and Station Services menus, exclusions for null-output and main-menu quads |
| `src/dxbc_fanout.h` | `kHoloPrograms`, `findHoloProgramSlot()` | 3D ship hologram pixel shaders (keep exactly 3 logical slots by adding a field per build so the `UiLayer::holoPatchedPs_[3]` cache stays bounded) |
| `src/cobra_camera_inject.h` | `kDeferredLightingVsHash`, `kDeferredLightingPsHash`, `kMapCanvasVsHash*`, `kMapCanvasPsHash`, `kMapSpriteVsHash*` | Pass 35 deferred lighting, Galaxy Map, System Map, Orrery, FSS |
| `src/weapon_motion.h` | `isSkinnedNpcVertexShader()`, `isExcludedStaticWorldVertexShader()` | 16 skinned NPC/character VS hashes and 12 excluded static-world VS hashes |
| `src/celestial_motion.h` | `kCelestialPatchVsHash*`, `isCelestialPatchVertexShader()` | Planetary surface shaders for `CelestialMotionTracker` |
| `src/shader_probe.h`, `src/d3d11_proxy.cpp` | `EdpeClassifyLoadingHoloVs()`, `EdpeIsLoadingHoloPs()` | 16-byte DXBC digests for loading-screen hologram VS and PS |
| `src/loading_mesh.cpp`, `src/loading_mesh.h` | `LoadingMeshReplacer::tryReplaceDrawIndexedInstanced()` | `kLoadingScreenHoloIndexCount` (231870 for Commander), `kLoadingScreenTurntableScale` (0.8f), secondary submesh suppression for ship holograms |

Station light flare and glare FNV-1a-64 VS/PS hash tables live in `src/flare_stab.h` — update those tables along with the rest of the shader hashes when a game patch recompiles shaders.

## 4. Engine hooks for Optimized Stations (`src/station_opt_hooks.h`)

The `edpe::station_opt` subsystem hooks Cobra's internal culling functions directly and reads engine structs. If an address or byte witness fails verification, the subsystem stands down automatically without affecting the rest of the mod.

All build-specific constants live in `src/station_opt_hooks.h` (used in `src/station_opt_hooks.cpp`). After each `EliteDangerous64.exe` update, check these in Ghidra:

- per-build RVA profiles (`kBuildProfiles` in `src/station_opt_hooks.h`, currently supporting builds `337764`, `337574`, and `337337`): `storeHookRva`, `rigVetoHookRva`, the four `padReaderRvas`, and the two `producerBVetoRvas`;
- byte witness offsets inside `kStoreHookRva`: `kStoreWitnessArg5Off`, `kStoreWitnessNode18Off`, `kStoreWitnessAdmitted234Off`, `kStoreWitnessViewMask208Off`;
- argument ABI (in build 337337, `0x439F860` receives `record` as the 5th argument at `[RSP+0x28]`, while `a2` is a 64-bit `viewMask`);
- struct field offsets: `kNodeNameOffset` (`+0x00`), `kNodeMeshDescOffset` (`+0x08`), `kMeshDescLocalSphereOff` (`+0x20`), `kRecordNodeOffset` (`+0x18`), `kRecordLocalXformOffset` (`+0x190`), `kLocalXformParentPtrOff` (`+0x50`), `kRecordViewMaskOffset` (`+0x208`), `kRecordAdmittedOffset` (`+0x234`), `kRecordGroupCenterOffset` (`+0x240`), `kRecordGroupRadiusOffset` (`+0x280`), `kRecordAuxChildCountOff` (`+0x290`), `kRecordChildCountOff` (`+0x2B0`), `kRigOffscreenStateOff` (`+0x3A8`), `kRigDataPtrOffset` (`+0x370`), `kRigDataVisibleFlagOff` (`+0x629`), `kTraversalRenderCtxOff` (`+0x00`), `kRenderCtxView0OriginOff` (`+0x00`).

## 5. Tests, in-game verification, and docs

After updating the code, update the unit tests for the new constants and run the full CTest suite:

```powershell
cmake --build build-ninja
ctest --test-dir build-ninja --output-on-failure
```

Pay close attention to the tests that directly validate version-dependent layouts and hashes:

- `temporal_math` (`tests/temporal_math.cpp`): `SceneCbLayout`, `isExactFunctionEntry()`, `verifyRefreshFunctionBytes()`, and `UNWIND_INFO` parsing;
- `cb_map_bounce`: `cb1` `ByteWidth` filtering;
- `dxbc_fanout`: DXBC patching for the new `cb1` slots and `kHoloPrograms`;
- `motion_gpu` (`tests/motion_gpu.cpp`): skinned NPC VS hash assertions;
- `loading_mesh` (`tests/loading_mesh_test.cpp`): loading hologram DXBC digest classification and multi-submesh replacement;
- `station_opt` (`tests/station_opt_test.cpp`): hook gating and struct layout invariants;
- `proxy_smoke` and `proxy_shader_probe`: `dxgi.dll` load and baseline shader probe.

Before releasing, test five scenarios in-game and confirm `edpe.log` has no hook rejections or shader tag mismatches:

1. Loading screen (both ship and Commander variants, checking scale and that secondary submeshes do not duplicate).
2. Ship cockpit docked and in space: sharp Native UI, frosted backdrops, 3D holograms, orbit lines, and no jitter flicker.
3. ESC menu, Station Services, Galaxy Map, and System Map: jitter pauses or resets cleanly without artifacts.
4. On-foot concourse: stable motion vectors for NPCs (`WeaponMotion`) and no viewmodel weapon ghosting.
5. Upscalers (DLSS / FSR / XeSS / TAA), Frame Generation, and clean game exit without crashes in `ngx_context.cpp` or during hook teardown.

Finally, update the current build number, `cb1` byte width, RVAs, and hash tables in the repository docs: `README.md`, `docs/motion-pipeline-architecture.md`, `docs/render-passes.md`, and `docs/runtime-subsystems-and-config.md`.