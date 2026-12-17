# EDPE developer test module (`tools/test_module`)

In-game self-test and scripted capture for the EDPE upscaler stack, plus the driver scripts.
Built only with `-DEDPE_BUILD_TEST_MODULE=ON`; a default (release) build contains none of it.
Full workflow documentation: [docs/developer-test-harness.md](../../docs/developer-test-harness.md).

| Path | What |
|---|---|
| `edpe-test.ps1` | Driver: `Status`, `Build`, `Deploy`, `Collect`, `Restore`. `Get-Help .\tools\test_module\edpe-test.ps1 -Full` lists the parameters. Refs with this folder build tracked (`-DEDPE_BUILD_TEST_MODULE=ON`); older refs fall back to the worktree + `apply_hook.py` injection |
| `edpe_debug_api.h` | Versioned plain-C ABI between the host hook and the module (v2.3: packed major/minor, byte-size handshake, dynamic provider list `providerCount`/`providerInfo`, DRED toggle + live armed state `dredArmed`/`dredTrackedCount`, module→host `wantsFrame` function pointer on `EdpeDebugModule`), plus `EdpeDebugParseReport` for offline report parsing |
| `debug_hook.{cpp,h}` | Host side: loads `edpe_debug.dll` when dev mode is on (`[Overlay] DEV` first, `[General] DEV` fallback per config.h), exposes the host table, logs timeline markers. `EdpeDebugTick(devMode, menuVisible)` is called once per Present from the UI frame, before its input early-return; it polls DRED first (self-gated), so ini-armed DRED runs even with DEV=0 |
| `debug_dred.{cpp,h}` | DRED for the bridge's D3D12 devices; inline no-ops when `debug_dred.cpp` is not linked. Gated by `[Test] Dred` in `edpe.ini` (default 0): zero DRED calls when off |
| `test_module.cpp` | The module (`edpe_debug.dll`): self-test, switch stress, scripted FG capture, report writer, "EDPE Developer Tests" menu tab |
| `capture_section.inc` | Scripted PresentMon capture, included into `test_module.cpp` |
| `analyze_capture.py` | Prints the per-phase table for a capture folder |
| `present_mode_timeline.py` | Present-mode timeline from a capture folder (used by `Collect`) |

```powershell
.\tools\test_module\edpe-test.ps1 Status
.\tools\test_module\edpe-test.ps1 Deploy -Ref <branch> -AutoRun -AutoExit
.\tools\test_module\edpe-test.ps1 Collect -Scene "main menu"
.\tools\test_module\edpe-test.ps1 Restore
```

## Release-clean gate

- `EDPE_BUILD_TEST_MODULE=OFF` (default): no code from this folder in `dxgi.dll`, no
  `edpe_debug.dll` target; gated test-only code and host exports compile in only under
  `EDPE_TEST_EXPORTS`. Nothing to forget to turn off.
- `EDPE_BUILD_TEST_MODULE=ON`: diagnostic build — `dxgi.dll` + `edpe_debug.dll` + SDK runtimes.
  The hook compiles on FSR4 and pre-FSR4 trees (`EDPE_DEBUG_HAS_FSR4` probed from the tree).
- CI: standard runners have no GPU or desktop session, so they build with the option OFF and
  run only the offline tests (`test_module_report` parses a fixture report through the module's
  exported parser; no GPU, no game).
- Test builds (`.github/workflows/test-build.yml`, test branches only): the workflow does **not**
  set `-DEDPE_BUILD_TEST_MODULE` in its own Configure step (it delegates to the reusable
  `build-edpe` action, which likewise does not set it). The option defaults to `OFF`
  (`EDPE_BUILD_TEST_MODULE`), so a test build from CI does not contain the module unless someone
  passes `-DEDPE_BUILD_TEST_MODULE=ON` explicitly (or flips the default). When built,
  `edpe-test.ps1 Build` archives `dxgi.dll` and `edpe_debug.dll` together in the per-commit
  build archive and `Deploy` places them side by side in the game folder; CMake does not
  stage the module into `build/stage`, so CI test-build bundles never contain it.

## DRED toggle

`[Test] Dred` in `edpe.ini` (default `0`). The host hook refreshes it from the file beside
`dxgi.dll` (the same path the checkbox writes): `EdpeDebugDredRefresh` re-reads the ini,
throttled to ~1 s by its callers, and while DRED is armed `EdpeDredPoll` throttles its own
re-read to about once a second; the developer test window's checkbox writes the same key. When off, no DRED API is
touched at all (no FORCED_ON, no `GetDeviceRemovedReason`). When on, devices created after the switch carry DRED
— it must be armed before device creation, so a bridge restart re-arms existing devices. The
developer window shows live arming state (via `dredArmed`/`dredTrackedCount`): green "armed:
N device(s) tracked" once FORCED_ON has run, orange "not armed yet" until then. DRED covers
the bridge's D3D12 devices; a pure-D3D11 session (native AA, FSR 3.1.2 without the bridge)
has nothing to arm and shows orange — that is correct, not a gap.
