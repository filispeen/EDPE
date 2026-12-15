# Owner review — fix/issue58-round7

- **Branch:** `fix/issue58-round7` (local working branch; FF into `feat/DebugModule` for push)
- **Base:** `fork/feat/DebugModule@80ce925` (PR #58 head)
- **Head reviewed:** `78c3f72` (15 owner-point commits + 1 comment-clarification commit)
- **Date:** 2026-12-14
- **Profile:** `owner-review-profile` v1.2.0 (`PROFILE.md`, feedback rounds 2026-12-10 / 2026-12-11)

## Findings

### Blocking
None. All 15 owner round-7 points are addressed, one commit each, and the build + offline test gates pass (`cmake --build build-test` exit 0; `test_module_report` and `atomic_file` pass).

### Nits (all taken this session, folded into `78c3f72`)

1. **`debug_hook.cpp:436` `EdpeDebugWantsFrame` — misleading cost comment.** The original comment implied a cheaper path than the relaxed atomic load it actually performs ("do not pay the tryLoad()/ABI handshake at all" — that handshake was never on this path). Profile P4 ("no cost when idle") wants the true cost stated. Fix: comment now states one relaxed load per frame, no I/O, handshake stays in `EdpeDebugTick`. **Taken.**
2. **`debug_dred.h:47` `EdpeDebugDredRefresh` — declaration without an in-tree direct caller.** Every consumer reaches the refresh through `g_edpeDredFns.refresh`; the free declaration was reachable but uncalled, which reads like a loose end. Profile P3 ("one way to reach it"). Fix: comment names the fn-ptr as the single reach path and notes the loader-lock boundary. **Taken.**
3. **`test_module.cpp:792` Abort `SameLine` placement comment.** The inline rationale was terse about the disabled case. Fix: comment states why Abort is gated on `running` (nothing to abort when idle) and why it does not pair with the fgOn warning line. **Taken.**

## Profile items checked and passed

- **P1 state observable:** `statusText` now live through confirm/off windows (point 11); banner text never shows a bogus "s left" while pending (`phaseStartMs` untouched on the pending path); ABI bump 2.1→2.2 in one place (`edpe_debug_api.h:21`).
- **P2 both directions:** fsr4 `EndDisabled` now symmetric with its `Begin` (point 1); the fgOn warning and Abort gates each balanced; teardown (`EdpeDredUnregister`) stays ungated/idempotent (unchanged).
- **P3 one source of truth:** report-format contract now writer-emits-original-order matching parser+`kReport` (owner directive, point 2); DRED refresh has one home (`debug_dred.cpp`) reached via one fn-ptr; `wantsFrame` flag has one publisher (module `tick()`) and one reader (`UiOnPresent`).
- **P4 idle cost:** no ini read per frame — refresh is `std::call_once`; `EdpeDebugWantsFrame` is a relaxed load; dwmapi static link dropped (point 10), resolved dynamically only where used.
- **P5 boundaries:** ABI size gate relaxed to `offsetof(dredArmed)` with the copy still clamped to `min(host->size, sizeof)` (point 6); `analyze_capture.py` guards `secs <= 0` and closes handles with `with` (point 9); capture name buffer is `std::string`, never truncated.
- **P6 concurrency/comments:** comments now match the code (points 13); refresh is `call_once`, flag store relaxed with a stated reason; no new check-then-act on shared state.
- **P7 tests honest:** `test_module_report` passes against the reconciled writer/parser contract; harness `-Ref` export path fixed (temp-zip + external junction for `$src`, point 4); `check_linux_shaders.py` PASS.
- **P8 scope:** diff is 14 files, all test-module/harness/docs — no vendor binaries, no unrelated `upscaler_dejitter` change, docs scoped to this branch (point 14).

## PR text discrepancies

- **`upscaler_dejitter` (ctest #13) fails** — reproduced on the clean baseline config (`build-ninja`, no branch changes): pre-existing GPU/tolerance failure, **not** introduced here. PR body must list it as a known pre-existing GPU-dependent failure, not claim "all ctest green". State honestly: offline + non-GPU tests pass; dejitter GPU test not re-baselined in this branch.
- **`EdpeDebugWantsFrame` / ABI v2.2** is a host+module contract change: PR body should note the minor bump and that an older module leaves `wantsFrame` NULL (host reports 0, banner feature inert) — graceful degradation, not a hard requirement on the module.
- Commit count: 16 (15 owner points + 1 comment clarification). Update PR body / INDEX head to `78c3f72`.

## Not tested (state in PR)
- In-game: banner visible with menu closed during `m0` capture; DRED arms at first device creation without `edpe_debug.dll`; Abort button layout. Game folder is vanilla; needs a deployed session.
