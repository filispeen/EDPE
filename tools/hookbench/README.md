# hookbench

Measures the CPU cost of the D3D11 calls that EDPE hooks, from outside Elite Dangerous, so any
build can be compared without the game.

`hookbench.exe` links `d3d11.dll` and `dxgi.dll` normally. A `dxgi.dll` next to the executable
(the EDPE proxy) is loaded the same way as in the game. With no `dxgi.dll` there, the system DLL
is used, which gives the driver-only baseline. EDPE overhead = proxy run minus system run.

Each frame submits a fixed set of calls and then Presents. Only the submission is timed (two QPC
calls per frame), so there are no per-call timers in the result.

Phases (one JSON line each):

- `mixed`: the in-game call mix from the DEV=1 timing log at the CPU-bound station spot: 30,000
  draws, 1,900 Map/Unmap pairs (one of them the 5,376-byte scene constant buffer), 1,650
  PSSetSamplers and 120 OMSetRenderTargets, spread through the draws.
- `draw`, `map`, `sampler`, `rt`: one call type only, for per-call cost.

`--mix cbSmall=N,cb192_208=N,cbMid=N,cbLarge=N,vertex=N,index=N` sets the relative weight of
each buffer kind in the Map/Unmap work (default `cbSmall=5,cb192_208=1,cbMid=6`). The kinds match
the `kind [...]` part of EDPE's DEV=1 `EDPE map census` log line, so the game's mix can be copied
in. Vertex and index buffers are streamed with NO_OVERWRITE and DISCARD on wrap. `run.ps1 -Mix`
passes it on.

`--replay edpe-scenecb-*.bin` replays a capture made by EDPE in the game (DEV=1, create
`edpe_scene_capture.request` next to the game executable). Whenever the mix picks a buffer kind
EDPE parses (cb5376, cb192_208, cbMid), the next captured buffer is mapped instead, in the game's
order and at its real width, so EDPE's parse sees Elite's real content. `run.ps1 -Replay` passes
it on.

The capture must contain MAIN-camera records (projection scale ~1.05, far plane 0.025). A replay
with no MAIN records is rejected at load (exit 6): mapping synthetic bytes instead would measure
the wrong thing, since EDPE rejects them every frame (PARSEFAIL reason=6). `--self-test` bypasses
this gate so its own assertions can run against a synthetic-only fixture.

`--heartbeat N` prints `frame <n> fg=<0|1> present_ms=<x>` to stdout every N frames and flushes
live, so a harness can watch progress and detect hangs. `--sleep-ms N` sleeps after each Present,
throttling the run so the window stays on screen through a capture window. `--label S` tags the
jsonl line with a run label for post-hoc filtering. `--fg-cycle N` cycles the FG test path every
N frames (distinct from `--fg-present N`, which arms `EDPE_TestFgPresent`; see Present-mode
capture below).

`--jitter 1` calls `EDPE_SetJitterTestOverride`, so the hooks take the jitter-active paths as if
an upscaler were running.

## Build

Requirements: 64-bit Windows, CMake ≥ 3.25, an MSVC x64 toolset (Visual Studio 2022 or
BuildTools; developer shell not required — plain shells work). `EDPE_DXGI` builds with no
SDK fetch step.

CMake, under the existing probe option `EDPE_BUILD_PROBES` (OFF by default):

```powershell
cmake -S . -B build-ninja -G Ninja -DCMAKE_BUILD_TYPE=Release -DEDPE_BUILD_PROBES=ON
cmake --build build-ninja --target hookbench replay_parse_test
ctest --test-dir build-ninja -R "replay_parse|hookbench_smoke" --output-on-failure
```

- `hookbench` builds only with `-DEDPE_BUILD_PROBES=ON`; a default build does not compile it.
- The offline replay-parser test (`replay_parse_test`) runs headless, no GPU. The black-box
  smoke suite (`tests/test_hookbench.py`) skips its GPU cases when no D3D11 adapter is present.
- Tier-2 modes (`--draw-hooks`, `--fg-present`) need proxy exports (`EDPE_BeginDrawHooksForTest`,
  `EDPE_SetSceneDepthForTest`, `EDPE_TestFgPresent`) that are not on master yet; they arrive
  with the frame-generation work. `run.ps1` probes for them per config: an export-less build
  DEGRADES to tier-1 — renamed `-tier1(no-export)`, loud on stdout, every artifact records the
  skip. Tier-1 numbers can never masquerade as tier-2 evidence.

## Tier 2: draw hooks

`--draw-hooks 1` (or `run.ps1 -Tier2`) needs an EDPE build exporting `EDPE_BeginDrawHooksForTest`
and an upscaler backend in `edpe.ini` (`run.ps1 -Tier2` sets FSR 4 Performance and copies the
FidelityFX and D3D12 DLLs). EDPE then hooks the benchmark's draws as it does Elite's once it has
seen the scene passes. With `EDPE_SetSceneDepthForTest` the benchmark's depth buffer becomes the
scene depth, so each draw runs the weapon-motion capture checks that `DrawHookFastPath` skips.
`--scene-draws F` sets the share of render-target blocks drawn against the scene depth buffer.

**Capability probe:** `run.ps1 -DrawHooks`/`-Tier2` probes each build's `dxgi.dll` for
`EDPE_BeginDrawHooksForTest` before launching. On a build without it the sweep does not abort:
that config is stripped of tier-2 flags, renamed `-tier1(no-export)`, and prints one
`SKIP tier-2 <name>: ... lacks EDPE_BeginDrawHooksForTest - degrading to tier-1` line. The
label is what `summarize.py` groups by, so a degraded run cannot pollute tier-2 comparisons.
There is no ini fallback: plain `DrawHook=` has no reader in any EDPE ref (binary-grep audit
over the whole tree, 2026-12). The probe uses `-SimpleMatch` — a regex `.` would match any
byte and could pass a corrupted name, silently measuring unhooked.

`--scene-mrt 1` (or `run.ps1 -SceneMrt`) builds a Cobra-shaped main-scene pass: 4 MRT color
targets plus an R32G8X24_TYPELESS depth, at 16:9 (swapchain/depth/G-buffer/viewport 256x144).
Without it EDPE never sees a scene pass it recognises, so reconstruction is skipped. With it, plus
`--draw-hooks 1` and an upscaler backend at Backend=2/3 (`wantReactiveMask`), `tryTemporalUpscale`
runs in the benchmark.

With `--scene-mrt 1` the upscaler path does run, so draws after the upscale are modelled. Without
it the upscaler never runs and no post-upscale draws (HUD/UI) appear; the DEV=1 census `draw [...]`
part counts those in the game.

## Scene presets

`--preset day` or `--preset night` sets the call counts, the Map/Unmap buffer mix, the share of
instanced draws (`--instanced-draws`, which leave EDPE's capture check at the size gate as the
game's do) and the share with a viewmodel stencil reference (`--viewmodel-draws`), all taken from
the DEV=1 census at the CPU-bound station spot (day: about 36,000 draws per frame; night: about
12,600). With `--draw-hooks 1` the rig's draw census then matches the game's (size gate / fast
skip / full check, day 23,268 / 10,535 / 315 against 24,502 / 11,086 / 336), so draw-path results
need no manual scale factor. Later arguments override the preset.

**Driver quirk:** on the current AMD driver (0.78.16-251117a / 32.0.32029.2010), minimal
invocations (no `--preset`) crash with `0xC0000005` during D3D11 setup. Always pass
`--preset day` (or `night`). The test suite and `_gpu_available()` do this; a hand-run that omits
it looks broken but is not. NVIDIA/Intel: untested so far — first runs there are validation, and
`--sleep-ms` / present-mode thresholds may need per-vendor retuning.

## Use

**Requirements:** tier-1 runs need only the built exe + `dxgi.dll` (what the commands below
produce) and a desktop with a D3D11 adapter. No game, no SDK, no PresentMon, no python, no
admin for tier-1 sweeps. `-Capture` adds: PresentMon (auto-discovered, see below), python
(`python`, on PATH), and a real desktop session — it presents on screen. Elite must be closed
for every mode (guard refuses otherwise).

Elite must be closed. Builds come from the CMake build dir (`-BuildDir`, default: auto-detected
`build-ninja` or `build` at repo root) or from named archives under `<repo>\builds\<name>`:

```powershell
cmake --build build-ninja --target hookbench          # once, with EDPE_BUILD_PROBES=ON
.\tools\hookbench\run.ps1                             # system + 'current' (build-ninja dxgi.dll), 3 rounds
.\tools\hookbench\run.ps1 -Builds <sha>,<sha> -Rounds 3   # archives under builds\<name>
python tools\hookbench\summarize.py tools\hookbench\out\<stamp>\results.jsonl

# reactive-on run at Backend=2 with scene MRT + draw hooks, labelled:
.\tools\hookbench\run.ps1 -Builds <sha> -Rounds 3 -Preset day -Backend 2 -SceneMrt -DrawHooks
```

Defaults: `-Builds` empty = the freshly built `dxgi.dll` in `-BuildDir` as one config named
`current`; `-Rounds 3`, `-Preset day` (the AMD driver crashes preset-less invocations, so the safe
shape is the default), `-Phases mixed,draw,map,sampler,rt`, `-Jitter 0,1`. `-SwitchBuilds` empty =
auto-detected: any selected build whose `dxgi.dll` contains `DrawHookFastPath` splits into
`-fp-on`/`-fp-off`, the rest run once (binary grep, same class as the export probe). `-Builds`
accepts a comma-joined string or an array.

Direct `hookbench.exe` invocation (no ini generation):

```powershell
.\tools\hookbench\bin\hookbench.exe --frames 600 --warmup 120 --preset day --label b2-reactive `
  --replay captures\edpe-scenecb-<stamp>.bin --scene-mrt 1 --draw-hooks 1 `
  --out results.jsonl
```

`run.ps1` writes an `edpe.ini` per configuration with no upscaler, no frame generation, DEV=0 and
`AutoSyncEliteConfig=0`, so Elite's own settings are never touched. Builds listed in
`-SwitchBuilds` run with the fast-path switches both on and off.

`run.ps1` params beyond `-Builds`/`-Rounds`:

- `-BuildDir <dir>`: folder holding the built `dxgi.dll` (CMake binary dir; per-config
  subfolders like `Release\` are resolved automatically). Default: the newest existing
  `build*` dir at repo root that contains a dxgi.dll (`build-ninja` and `build` checked
  first, newest-first so the pick is deterministic).
- `-Backend N`: overrides the ini `[Upscaler] Backend` value. 0=None (bypass), 1=NvidiaDlss,
  2=AmdFsr (FSR 3.1), 3=Taa (Modded TAA, reactive ON, no FFX DLLs), 4=BasicTaa upstream. On
  branches with FSR 4, Backend=4 is remapped to AMD FSR 4 (`AmdFsr4`). Reactive is requested only
  at Backend=2/3 (`wantReactiveMask = Taa || AmdFsr`).
- `-DrawHooks`: force `--draw-hooks 1` without the full `-Tier2` config (reactive-on runs at
  Backend=2/3 need the draw hooks so EDPE observes scene color/depth).
- `-SceneMrt`: force `--scene-mrt 1` (Cobra-shaped G-buffer; required for reconstruction in replay).
- `-SceneDraws F`: pass `--scene-draws F`.
- `-Preset day|night`: pass `--preset`.
- `-FfxDir <dir>`: source for the FidelityFX/D3D12 DLLs copied into the config dir. Default:
  `external\FidelityFX` (populate with the repository's `tools\fetch_ffx_dx11.py`), then
  `%EDPE_TEST_DIR%\builds`.
- `-PresentMon <exe>`: PresentMon binary. Default `''` = discovered: PATH command, AMD Adrenalin
  bundle (`C:\Program Files\AMD\CNext\CNext\PresentMon-x64.exe`), winget/Intel candidates. None
  found keeps the existing skip-with-warning behavior on `-Capture`.
- `-Bridge`: DRED bridge proof against a hookbench-DRED-injected `dxgi.dll` (see "DRED bridge
  proof" below). Passes `--bridge 1` to every staged-build config, writes `[Test] Dred=1` to
  the run-dir ini, forces FidelityFX staging (the factory-path proof needs it), and names the
  DRED path (`factory`/`system`) per launch on console and in the run log. Non-injected builds
  exit **8** at launch; `-SelfTest -Bridge` fails named on the same.
- `-OutDir <dir>`: results directory (`results.jsonl`, `meta.json`, `run-*.log`,
  `failures.txt`). Default `''` = `out\<timestamp>`. run.ps1 also stages per-config run
  dirs (hookbench.exe + build DLLs + edpe.ini) under `<OutDir>\runs\`, so pass a fresh
  or dedicated directory — never a folder holding other artifacts.

`run.ps1` never passes `--require-edpe` to hookbench — that gate is manual-invocation only. It
also requires the loaded proxy's directory to equal the exe directory (mismatch exits 6 naming both
paths); under `run.ps1` exe and build DLLs are always co-located, so the check can only fire on
hand-run launches.

`--out <path>` open failures are fatal: hookbench exits **12** naming the path (results would
otherwise print to stdout only and the evidence file would silently not exist). Exit-code map:
`0` ok, `2`–`7` setup/gate failures, `8` `--bridge` on a non-DRED-injected dxgi.dll,
`9` self-test fail, `10` device-lost, `11` jsonl truncation
guard, `12` bad `--out`. Under `bisect-run.ps1` any hookbench non-zero surfaces as git-bisect
skip (125) — read stderr, not the exit code.

### DRED bridge proof (`--bridge` / `-Bridge`)

`hookbench.exe --bridge 1` verifies the loaded `dxgi.dll` is a hookbench-DRED-injected build:
it byte-probes the binary for the UTF-16LE `EDPE DRED:` log marker and exits **8** naming the
missing injection otherwise — never silently unmeasured. Each results.jsonl line carries
`dredInjected: 1`. `run.ps1 -Bridge` stages the proof end to end: precheck-probes each build's
`dxgi.dll` (throws under `-SelfTest`), writes `[Test] Dred=1` to the run-dir ini, forces
FidelityFX staging, and names the DRED path per launch (`factory` when the agility
`D3D12\D3D12Core.dll` is staged, `system` otherwise) on console and in the run log.

The injector itself — `apply_dred_hook.py` — is a **local script, not in this repo** (kept on the
private `local/hookbench-dred-inject` branch): it injects the DRED hook into a throwaway EDPE
tree before `cmake --build`; only results survive, never the injected code. Error messages naming
`tools/hookbench/apply_dred_hook.py` refer to that local copy. Under `-Capture` the capture child
is killed via `Stop-Process`, so the injected bridge's own DRED unregister never runs — recorded
as `bridge_note` in every `capture-status-*.json`, alongside `bridge_requested` and
`bridge_injected` (the marker probe's verdict, done pre-launch so it survives the kill).
`run.ps1 -SelfTest -Bridge` validates those capture artifacts: every non-system config must
record `bridge_requested=1` and at least one must report `bridge_injected=1`; unreadable status
json fails named.

### P0 self-test gate (`hookbench.exe --self-test`)

`hookbench.exe --self-test --replay <capture>` is the one-command replay-validity gate. It forces
replay + `--scene-mrt 1` + `--draw-hooks 1` + `--preset day`, runs 30 frames (past EDPE's
~25-frame scene-observation warmup), then scans `edpe.log` and asserts: `mainFrames >= frames`,
zero `PARSEFAIL`, and at least one `tryTemporalUpscale executing` (positive proof reconstruction
ran). Prints `SELFTEST PASS/FAIL: ...`, exits 0 / 9. Run it before any measurement that claims
reconstruction ran. Needs the tier-2 exports (see Build).

Note: `hookbench.exe --self-test` (replay latch gate, exit 0/9) is **not** the same as
`run.ps1 -SelfTest` (capture-health check, below). Different things; same word.

### Tests

```powershell
ctest --test-dir build-ninja -R "replay_parse|hookbench_smoke" --output-on-failure
# or directly:
.\build-ninja\replay_parse_test.exe                # offline: parse walk + MAIN classification, no GPU
python -I tests\test_hookbench.py build-ninja\hookbench.exe   # black-box; GPU tests skip without adapter
```

`replay_parse_test` covers the record walk and MAIN-camera classification (`mainPayloadOffsets`,
`isMainProjBlock`) — including the +16 payload-vs-header offset regression — with no GPU or files.
`test_hookbench.py` is black-box over `hookbench.exe`; GPU-dependent tests skip cleanly when no
D3D11 adapter is available. Real scene captures for the replay accept test are local only: put
files matching exactly `edpe-scenecb-*.bin` (the name EDPE's DEV=1 capture writes,
`edpe-scenecb-<YYYYMMDD-HHmmss>.bin`) under `tools\hookbench\captures\` (gitignored); without
them those cases skip.

## Present-mode capture (`-Capture`)

`run.ps1 -Capture` runs each configuration under PresentMon and scores the present path
(`Hardware: Independent Flip` vs `Composed: ...`) with `present_mode_timeline.py`, so a
present-mode regression can be caught without launching Elite. Needs a real desktop session —
`-Capture` presents on screen; headless hangs.

```powershell
.\tools\hookbench\run.ps1 -Builds <sha>,<sha> -Rounds 1 -Capture -CaptureSeconds 8
.\tools\hookbench\run.ps1 -SelfTest        # harness health check, 3 short captures
```

- `-CaptureSeconds N`: how long PresentMon records per config. hookbench renders at ~250fps
  (`--sleep-ms 4`) so it stays on screen through the whole window.
- `-CaptureFgPresent N`: arms EDPE's real FG runtime (`EDPE_TestFgPresent`) every N frames and
  tears it down, exercising the D3D12 proxy presenter lifecycle. Needs a build whose `dxgi.dll`
  exports `EDPE_TestFgPresent`; on an export-less build the FG request drops to 0 and the
  baseline present path still captures (one loud SKIP line, `fg_requested`/`fg_armed`/`fg_skip`
  recorded in `capture-status-*.json`). **Preflight copies `amd_fidelityfx_framegeneration_dx12.dll`
  into the config dir automatically** (without it EDPE hangs during FG init and nothing records).
- `-SelfTest`: overrides the config list to system / current-no-FG / current-with-FG, 5s each,
  and prints PASS/FAIL per config. Run it before any real measurement to prove the capture harness
  is healthy. Exits non-zero if any config fails. This is the **capture-health** self-test,
  distinct from `hookbench.exe --self-test` (the replay latch gate, exit 0/9).

`presentmon_run.ps1` also takes `-ExcludeDropped` (→ PresentMon `--exclude_dropped`), which drops
frames never displayed (`DisplayedTime == NA`). **Off by default:** unshown frames are a present-path
health symptom (the judder signature), so they are kept unless the caller explicitly opts out. Wrapper
exit codes: `0` CSV has frames, `2` ran but no rows (possibly wedged), `3` PresentMon binary missing.

Each capture writes `capture-status-r<r>-j<j>.json` (`status`, `frames`, `csv`, `ms_elapsed`,
`heartbeat_last`) and a `heartbeat-r<r>-j<j>.txt` (`frame <n> fg=<0|1> present_ms=<x>` every 120
frames) so progress and hangs are visible.

### PresentMon session rules (why the wrapper is written the way it is)

`tools\hookbench\presentmon_run.ps1` is the only PresentMon path. It exists because PresentMon
leaks its ETW trace session if it is not torn down explicitly, and Intel treats that as out of
scope (SECURITY.md: "stale named objects ... that prevents PresentMon from creating or servicing
later sessions" is not a bug they will fix). So the wrapper owns cleanup:

- **Unique session name per run** (`edpe-hb-<cfg>-r<r>-j<j>-$PID`) so concurrent or leftover runs
  never collide on one trace session.
- **`--timed N --terminate_after_timed`**: record for the window, then exit and flush on its own.
- **`--terminate_existing_session --session_name <name>`** in cleanup. This is the flag that
  actually releases a lingering session; `--stop_existing_session` only applies *before starting* a
  new one and leaks the session when used for cleanup (the accumulation wedge, `error 1450`).
- **Kill-by-name only if PresentMon lingers** past the grace, then terminate the session.

If captures stop producing CSVs, check `logman query -ets` for leaked `edpe-*` sessions; stop them
with `presentmon --terminate_existing_session --session_name <name>` (admin if owned by another run).

### Limits

hookbench's small non-foreground window sits on `Composed: Flip` and never reaches
`Hardware: Independent Flip`, so hookbench cannot reproduce the in-game FLIP->COPY judder. It
validates harness health and the FG lifecycle; an in-game capture stays definitive for PR present-mode
evidence.

## Bisect

Requirements: `git` on PATH; the worktree is created automatically (submodules initialized by
the script). The build needs the MSVC toolset; a plain shell is wrapped in vcvars when one is
found, so no developer shell needed.

`bisect-step.ps1` builds `dxgi.dll` at a commit (Release, in `<worktree>\build-bisect`) and runs
the map/rt/mixed sweep against it; `bisect-run.ps1` is the `git bisect run` helper (0 good / 1
bad / 125 skip).

```powershell
git bisect start <bad> <good>
git bisect run powershell -NoProfile -ExecutionPolicy Bypass -File tools\hookbench\bisect-run.ps1 -Metric map -Threshold 420
```

- Default bisect worktree: `hookbench-bisect` next to the repository (detached scratch, created on
  first use). Pass `-Worktree` to bisect inside an existing checkout.
- Overhead rows append to `tools\hookbench\out\bisect\log.txt`.

## What it covers

Tier 1 reaches the generic hook paths: Map/Unmap including the map-bounce pool, CB classification
caches and the scene-CB parse, PSSetSamplers, OMSetRenderTargets, and the draw hooks' common
checks. With `--scene-mrt 1` plus `--draw-hooks 1` at Backend=2/3, tier 2 reaches the temporal
reconstruction path: EDPE recognises the Cobra-shaped scene pass and `tryTemporalUpscale` runs
(reactive texture UAV+SRV dual-bind, the R-A regression path). It still does not reach paths that
need a full Elite frame with an upscaler running end-to-end: HUD interception and the FSR 4
evaluation on real game content. Those need an in-game capture.
