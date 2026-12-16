# Plan — debug-module-size-gate

## Ref

`fork/feat/DebugModule@e699087efd3f8fbb8d94e7a458fd9dff90ed993c`. All citations via `git show <ref>:<path>` (verified into temp copies `debug_hook_ref.txt`, `edpe_debug_api_ref.txt`, `test_module_ref.txt` under `%LOCALAPPDATA%\Temp\opencode\`). Target branch: `debug_hook_fix` (local worktree `work/debug_hook_fix`, tracks this ref).

## Problem

Owner review found the host's module-table size gate contradicts the documented `wantsFrame` optionality:

- `edpe_debug_api.h:147-149` (module contract): "the host zero-fills this table before init() and null-checks at every call site — the null-check is the single compat contract, **no size-gate constants**."
- `debug_hook.cpp:270`: `MODULE_TABLE_SIZE_MIN = sizeof(EdpeDebugModule)` — includes the v2.3 `wantsFrame` slot.
- `debug_hook.cpp:349` and `debug_hook.cpp:366`: refuse any module whose declared `size < sizeof(EdpeDebugModule)` — i.e. every pre-v2.3 v2.x module — while `debug_hook.cpp:313-314` and `:364-365` (host's own comments, quoted at `:364-365`) say "wantsFrame is optional by contract / the null-check is the whole compat story".
- `debug_hook.cpp:460`: the actual call site already null-checks (`g.module.wantsFrame ? g.module.wantsFrame() != 0 : false`) — the optional path exists but is unreachable through the gate.
- `debug_hook.cpp:267`: comment claims the threshold "covers every member the host calls (frame/shutdown/tick/wantsFrame)" — `shutdown` is never called by the host (`debug_hook.cpp:315-317`) and `wantsFrame` is optional per the same file.
- `debug_hook.cpp:351`: refusal log "undersized for ABI v2" names no level; a pre-v2.3 module's refusal cannot explain itself in the log.
- `test_module.cpp:956`: lists `wantsFrame` among HOST-table optional members; `wantsFrame` lives on the MODULE table (`edpe_debug_api.h:152`).

Symptom class: documentation/contract drift inside the ABI handshake. No runtime crash today (host and module build together, `test_module.cpp:971` declares full `sizeof`), but the gate silently contradicts the ABI doc and would refuse a future pre-v2.3 minor module that honors the documented contract.

## Design principles

1. **One compat mechanism per member.** For each appended member, the ABI names exactly one gate: size-threshold or null-check. `wantsFrame` is documented null-check-only (`edpe_debug_api.h:147-149`); the host gate must not contradict it. Falsifiable: grep host for size comparisons against `wantsFrame` offset/sizeof.
2. **Size gate covers required members only.** A size threshold may require only members the host calls unconditionally (`frame`, `tick`); the fix's threshold is `offsetof(wantsFrame)`, so it covers every slot below `wantsFrame`. Falsifiable: every member below `MODULE_TABLE_SIZE_MIN` at the ref is called without a null-check.
3. **Comments are payload, drift is a bug.** Every comment describing the handshake must match the code at the ref. Falsifiable: each quoted comment line vs the code lines it describes.
4. **No behavior change beyond the gate.** Frame-path code, `EdpeDebugWantsFrame()` semantics, and module-side init unchanged except where a comment/gate constant changes. Falsifiable via diff scope.

## Existing inventory (at ref)

Exists:
- `debug_hook.cpp:269` — `MODULE_SIZE_MIN_VERSION = offsetof(EdpeDebugModule, frame)` (covers `{version,size}`).
- `debug_hook.cpp:270` — `MODULE_TABLE_SIZE_MIN = sizeof(EdpeDebugModule)` (the offending constant).
- `debug_hook.cpp:318-319` — `ZeroMemory(&g.module, sizeof(g.module)); g.module.size = sizeof(g.module);` before init (host-side stamp; runs after zero-fill, before `init()` at `:325` — a module that declines init without writing size passes the size gates `:332/:349` on the stamp; caught by `initOk` `:357` and pointer re-check `:366`; see Open Q1 / findings F3).
- `debug_hook.cpp:332/340/349/357/366` — the five refusal gates.
- `debug_hook.cpp:460` — null-checked `wantsFrame()` call site.
- `edpe_debug_api.h:133-153` — `EdpeDebugModule` layout; `wantsFrame` last member, appended v2.3.
- `test_module.cpp:949-977` — module `EdpeDebugInit`; declares `out->size = sizeof(EdpeDebugModule)` (`:971`), fills `wantsFrame` (`:975`).
- `test_module.cpp:961` — module's host-table threshold already uses the optional-member pattern: `offsetof(EdpeDebugHost, dredArmed)`.

Does not exist / must change:
- No `offsetof(EdpeDebugModule, wantsFrame)` constant in host (the fix form).
- No "optional:" marker on `wantsFrame` in api.h (host-side v2.1 optional members have one at `edpe_debug_api.h:122`).

## Fix surface

Mechanism: **handshake validation constants + contract comments in the host's module loader (`tryLoad`, debug_hook.cpp)**. One-time boot path, not per-frame.

- Symptom "pre-v2.3 v2.x module refused despite documented optionality": change `MODULE_TABLE_SIZE_MIN` to `offsetof(EdpeDebugModule, wantsFrame)` (`debug_hook.cpp:270`); gates at `:349/:366` then require only `frame/tick`; `wantsFrame` stays optional via the existing null-check at `:460`. Matches the module-side pattern at `test_module.cpp:961`.
- Symptom "comment/code drift": reword `debug_hook.cpp:267`, `:304-306`, `:313-314` (keep); api.h `:147-149` stays as the canonical contract; add optional marker near `:152`; fix `test_module.cpp:956-957` member-table attribution.
- Symptom "unexplainable refusal log": reword `:351` message to name the required members/level.

## Tasks

1. [gate: citations re-verified at ref] Change `debug_hook.cpp:270` to `offsetof(EdpeDebugModule, wantsFrame)`; update the comment block at `:265-268` to state the threshold covers required members (`frame/tick`) and that `wantsFrame` is null-check-only.
2. Reword refusal message at `debug_hook.cpp:351` to name the missing required members (e.g. "module table undersized — needs frame/tick (size %u)").
3. Fix attribution comment `test_module.cpp:956-957` (`wantsFrame` is module-table, not host-table; ":957 every call site null-checks them" is false module-side — no module-side call site exists, it flows module→host per `edpe_debug_api.h:129`).
4. Add "Optional:" marker to `wantsFrame` declaration comment in `edpe_debug_api.h` (near `:152`); confirm `:147-149` remains the single canonical statement (no edit if already exact).
5. [gate: build] Build `EDPE_DXGI` with `EDPE_BUILD_TEST_MODULE=ON`; run `ctest -E "fg|presenter|fsr_fg"` (no game running).
6. Review diff; commit per repo hygiene (`git add <file>` explicit — imgui submodule quirk).

## Open questions

- Q1: `debug_hook.cpp:318-319` stamps `g.module.size = sizeof(g.module)` (host's compile-time size) before init; the module overwrites it with its own `sizeof` (`test_module.cpp:971`). Measured (findings F3): stamp runs before `init()` (`:325`), so a module that declines without writing size passes `:332/:349` on the stamp; only `initOk` (`:357`) and pointer re-check (`:366`) catch it. Decision open: drop the stamp or zero `size` after stamp? Fail-safe hardening, outside this PR's gate fix unless owner says otherwise.
- Q2: Should the refusal log at `:351` print the numeric minimum (`MODULE_TABLE_SIZE_MIN`) or only member names? Card proposes "needs frame/tick (size %u)". Decide at implementation.
- Q3: Does any offline tool (tests/, tools/) parse the exact refusal string "undersized for ABI v2"? Measured (findings F2): no — only `debug_hook.cpp:334/:351` and one comment at `test_module.cpp:954`. Reword safe.
