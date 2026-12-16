# Findings — debug-module-size-gate (code read)
**Ref:** fork/feat/DebugModule@e699087efd3f8fbb8d94e7a458fd9dff90ed993c (per plan header), read via git show, not working tree.

## F1 — Host size gate contradicts documented wantsFrame optionality
`debug_hook.cpp:270` `MODULE_TABLE_SIZE_MIN = sizeof(EdpeDebugModule)` + gates at `:349`/`:366` refuse any module declaring size < full struct, while `edpe_debug_api.h:147-149` states the null-check is the single compat contract ("no size-gate constants") and `debug_hook.cpp:313-314`/`:364` call `wantsFrame` optional. Implication: plan's fix (threshold → `offsetof(EdpeDebugModule, wantsFrame)`) is the correct alignment; confirmed.

## F2 — Refusal string unparsed elsewhere (Q3 answered)
`git grep "undersized" fork/feat/DebugModule -- tests tools bridge` → only hits: `debug_hook.cpp:334/:351` (the two refusal logs) and `test_module.cpp:954` (a comment). No offline tool or test parses "undersized for ABI v2". Rewording `:351` is safe.

## F3 — Host size stamp defeats zero-fill detection (Q1 answered)
`debug_hook.cpp:318-319`: `ZeroMemory(&g.module, ...)` then `g.module.size = sizeof(g.module)` — stamp runs before init (`:325`). A module that declines init without touching `size` passes the size gates at `:332/:349` on the host's own stamp; only `initOk` (`:357`) and the pointer re-check (`:366`) catch it. `test_module.cpp`'s refusals (`:950/:961/:962`) return 0 without writing `out->size`, so today this path is covered by `initOk`. Implication: stamp is latent-dangerous, not load-bearing; decision (drop stamp vs zero size) stays open as scoped behavior change.

## F4 — Module-side optional pattern already exists
`test_module.cpp:961` gates the HOST table at `offsetof(EdpeDebugHost, dredArmed)` — first optional member — exactly the pattern the host should copy for its MODULE-table gate. Confirms fix form; no new mechanism needed.

## Plan drift (for owner revision; plan NOT edited here)
1. Plan Problem cites api.h "`:147-151`" for the contract sentence; canonical span is `:147-149` (L150-151 are the hot-path rule). Card already corrected; plan reconcile should fix.
2. Plan Existing inventory `:318-319` describes the stamp as "note see Open Q1" — F3 now answers it; reconcile copies answer into Open questions.
3. Plan principle 2 wording ("required members only") vs fix threshold `offsetof(wantsFrame)` — already reworded in plan per r1 nit; no further drift.

## Open
- Q1 (measured): stamp runs before init, passes `:332` for a silent-declining module (F3). Decision open: drop `g.module.size = sizeof(g.module)` or zero `size` after stamp? Scope: fail-safe hardening, outside this PR's gate fix unless owner says otherwise.
- Q2: refusal log format — numeric minimum, member names, or both? Card proposes "needs frame/tick (size %u)". Decide at implementation.
- Q3 (answered): no parser of the refusal string outside debug_hook.cpp (F2). Reword safe.
