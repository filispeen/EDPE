# Card — debug-module-size-gate

**Branch:** `debug_hook_fix` · **Base ref:** `fork/feat/DebugModule@e699087efd3f8fbb8d94e7a458fd9dff90ed993c`
**Plan:** `.opencode/plan/debug-module-size-gate.md` · **Evidence:** owner review of `tools/test_module/` at base ref + findings doc (`findings-debug-module-size-gate.md`); citations via `git show`, temp copies under `%LOCALAPPDATA%\Temp\opencode\`

## Goal

Make the host's module-table size gate agree with the documented `wantsFrame` optionality: gate required members (`frame`/`tick`) by size, keep `wantsFrame` optional via its existing null-check. Fix the drift comments so contract text and code match at one ref.

## Path / fix table

| File | Line(s) at ref | Change |
|---|---|---|
| `tools/test_module/debug_hook.cpp` | 270 | `MODULE_TABLE_SIZE_MIN = sizeof(EdpeDebugModule)` → `offsetof(EdpeDebugModule, wantsFrame)` |
| `tools/test_module/debug_hook.cpp` | 265-268 | Comment: threshold covers required members (`frame`/`tick`); `wantsFrame` null-check-only (drop `shutdown`/`wantsFrame` from "host calls" claim) |
| `tools/test_module/debug_hook.cpp` | 351 | Refusal message names required members: "module table undersized — needs frame/tick (size %u)" |
| `tools/test_module/debug_hook.cpp` | 304-306 | Comment: drop "size-gate ... covers it" for `wantsFrame`; null-check is the compat path (plan fix surface) |
| `tools/test_module/test_module.cpp` | 956-957 | Attribution: `wantsFrame` is module-table optional, no module-side call site (flows module→host) |
| `tools/test_module/edpe_debug_api.h` | ~152 | Add "Optional:" marker to `wantsFrame`; `:147-149` stays canonical (no edit if exact) |

## Principles (same numbering as plan)

1. One compat mechanism per member — `wantsFrame`: null-check only.
2. Size gate covers required members only (`frame`/`tick`); threshold `offsetof(wantsFrame)` covers every slot below it.
3. Comments are payload, drift is a bug.
4. No behavior change beyond the gate.

## Engine sketch

```cpp
// debug_hook.cpp, tryLoad() — replaces L270:
constexpr uint32_t MODULE_SIZE_MIN_VERSION = static_cast<uint32_t>(offsetof(EdpeDebugModule, frame));  // unchanged (L269)
// Required members only: frame/tick. wantsFrame (v2.3) is optional by contract
// (edpe_debug_api.h): host zero-fills the table and null-checks at every call site.
constexpr uint32_t MODULE_TABLE_SIZE_MIN = static_cast<uint32_t>(offsetof(EdpeDebugModule, wantsFrame));
```

Both gates keep their form (`size < MODULE_TABLE_SIZE_MIN`); only the constant's value changes, so `:349` now accepts a pre-v2.3 v2.x module whose `wantsFrame` stays NULL (zero-fill at `:318`, null-check at `:460`). `:366`'s `!g.module.frame || !g.module.tick` stays the required-member gate after init.

## Reuse vs add-new

- Reuse: existing refusal gates (`:332/:349/:366`), existing null-check call site (`:460`), module-side optional pattern (`test_module.cpp:961`).
- Add-new: none. Constant redefinition + comment edits only.

## Steps

- [ ] `debug_hook.cpp:270` → `offsetof(EdpeDebugModule, wantsFrame)`; comment block `:265-268` reworded.
- [ ] `debug_hook.cpp:351` refusal message names required members + size.
- [ ] `test_module.cpp:956-957` attribution fixed (`wantsFrame` module-table, no module-side call site).
- [ ] `edpe_debug_api.h` optional marker at `wantsFrame`; confirm `:147-149` canonical.
- [ ] Build `EDPE_DXGI` with `EDPE_BUILD_TEST_MODULE=ON`; `ctest -E "fg|presenter|fsr_fg"` (no game running).
- [ ] Review diff; commit (`git add <file>` explicit — imgui submodule quirk).

## Open

- Q1 (measured, findings F3): host stamp `g.module.size = sizeof(g.module)` (`debug_hook.cpp:319`) runs before init; a module that declines without writing size passes the size gates `:332/:349` on the stamp (caught by `initOk`/`:366`). Decision open: drop stamp or zero size — fail-safe hardening, outside this PR unless owner says otherwise.
- Q2: refusal log format — numeric minimum, member names, or both? Card proposes "needs frame/tick (size %u)". Decide at implementation.
- Q3 (answered, findings F2): string appears only at `debug_hook.cpp:334/:351` and a comment at `test_module.cpp:954`; no parser outside these. Reword safe.

## Gates / rules

- Citations only from base ref (`git show`), never working tree of other branches.
- Fail open: gate change must not refuse a contract-honoring module; `EdpeDebugWantsFrame()` (`:460`) keeps its null-check.
- No push / no PR without explicit user request.
