# Mod compatibility architecture and implementation plan

Target: EDPE (Elite Dangerous Performance Enhanced), C++20 Direct3D 11 `dxgi.dll` proxy for *Elite Dangerous: Odyssey* on Windows (MSVC 2022, CMake + Ninja, CTest) and Linux/Proton (DXVK).  
Baseline: `master` (`7065383`).

## 1. Architectural invariants

1. `DllMain(DLL_PROCESS_ATTACH)` in `src/dllmain.cpp` never calls `LoadLibrary*`, `FreeLibrary`, `CreateDXGIFactory*`, `D3D11CreateDevice*`, or thread synchronization primitives. All proxy-chain initialization runs lazily once (`std::call_once` or `InitOnceExecuteOnce`) on the first exported API call outside the loader lock.
2. Every proxy chain is fail open by default. If a chained DLL fails to load, misses a required export, or fails interface initialization, EDPE falls back to the verified system module under `%SystemRoot%\System32\*.dll` without crashing the game.
3. When no third-party graphics proxy or injector is present, the per-frame hot path (`Present`, draw calls, `OMSetRenderTargets`) adds no extra COM queries, `Get*` state getters, or mutex locks.
4. Compatibility changes must fit EDPE's existing pipeline constraints:
   - The three-layer `UiLayer` (`hdrLayerTex_`, `ldrLayerTex_`, `multLayerTex_` in `src/ui_layer.h` and `src/ui_layer.cpp`) and `cb13` save/restore in `beginHoloRemap()` and `endHoloRemap()` remain the sole HUD separation mechanism.
   - Frame Generation (`D3D12ProxyPresenter` and `D3D11D3D12Bridge` in `src/d3d12_presenter.cpp`, `src/d3d12_bridge.cpp`, and `src/fg_integration.cpp`) keeps a clean HUD-less feed into optical flow (FSR FG / DLSS-G) and preserves single-owner frame pacing.
   - `dxgi.dll` in the game directory remains the single canonical entry point for EDPE.

## 2. Module boundaries and interface contracts

| Module | Responsibility | API contracts |
| :--- | :--- | :--- |
| `src/mod_compat.h`, `src/mod_compat.cpp` (new) | One-time scan of loaded modules (`EnumProcessModules` / `GetModuleHandleW`) after device init. Detects local `d3d11.dll`, chained `dxgi` targets, `nvapi64.dll`, `SpecialK64.dll`, `RTSSHooks64.dll`, `GameOverlayRenderer64.dll`, `DiscordHook64.dll`, `NvPresent64.dll`, and Linux env vars (`MANGOHUD`, `ENABLE_VKBASALT`, `GAMESCOPE`). | `ModEcosystemSnapshot edpe::detectModEcosystem()` (called outside `DllMain` and off the frame hot path); formats the `--- Mod Ecosystem ---` section for `EdpeLog()` and status lines for the `F5` overlay. |
| `src/system_dll.h` | Verified loading of `%SystemRoot%\System32\*.dll` with canonical path validation (`GetModuleFileNameW` plus `CreateToolhelp32Snapshot` fallback), self-load rejection, system DLL preloading, and module pinning. | `LoadVerifiedSystemDll(const wchar_t* name)`, `LoadChainedDllChecked(const wchar_t* systemName, const wchar_t* chainPath, const char* requiredExport, std::wstring* outResolved)`, `PinSelfModuleOnce()`, `PreloadCriticalSystemLibraries()`. |
| `src/dxgi_proxy.cpp`, `src/dxgi_proxy.def` | DXGI factory exports, fail-open forwarding for `DXGIDeclareAdapterRemovalSupport` and `DXGIGetDebugInterface1`, setting `RESHADE_DISABLE_LOADING_CHECK=1` before loading a chained DXGI DLL, and re-entrancy depth tracking. | `CreateDXGIFactory`, `CreateDXGIFactory1`, `CreateDXGIFactory2`, `DXGIDeclareAdapterRemovalSupport`, `DXGIGetDebugInterface1`. |
| `src/d3d11_proxy.cpp` | Cooperative forwarding of `D3D11CreateDevice` and `D3D11CreateDeviceAndSwapChain` to a local `d3d11.dll` (`ChainD3D11Dll`) with a `thread_local` depth guard; IAT `LoadLibrary*` bypass on the chained `d3d11.dll` when an external DXGI wrapper is active; COM device identity checks. | `areEquivalentComObjects(IUnknown* a, IUnknown* b)` (via `QueryInterface(IID_IUnknown)`), `resolveChainedD3D11Target()`, `installChainedLoadLibraryBypass(HMODULE targetMod)`. |
| `src/dxgi_observer.cpp`, `src/vtable_hook.h` | Thread-safe migration of `IDXGIFactory*` and `IDXGISwapChain*` hooking onto `edpe::VTableHook` (removing unsynchronized vptr swapping in `observedRelease`); hook for `IDXGISwapChain3::ResizeBuffers1` (slot 39); adaptive `LiveCopy` / `InPlace` selection based on System32 slot verification. | `IDXGISwapChain::Present` (slot 8), `ResizeBuffers` (slot 13), `ResizeBuffers1` (slot 39); `IDXGIFactory::CreateSwapChain` (slot 10), `IDXGIFactory2::CreateSwapChainForHwnd` (slot 15). |
| `src/ui_layer.cpp`, `src/context_census.cpp` | Context-gated VS fallback (Tier 1) for the 21 paired HUD vertex shaders during Pass 35 (only when `DepthWriteMask == ZERO`, excluding frosted backdrops and world-shared shaders); `beginHoloRemap()` support for modified hologram pixel shaders while preserving `cb13`; optional `[HUD]` shader allowlist. | `UiLayer::shouldInterceptDraw(...)`, `UiLayer::beginHoloRemap(...)`, and `IUnknown`-based device equivalence in `context_census.cpp` instead of raw pointer `==` comparisons. |
| `src/dllmain.cpp`, `src/crash_logger.cpp` | Split `DLL_PROCESS_DETACH` handling between `lpvReserved != nullptr` (process termination: fast exit with no unhooking or locks) and `lpvReserved == nullptr` (`FreeLibrary`: controlled teardown); conditional restoration of `SetUnhandledExceptionFilter`. | `DllMain`, `uninstallCrashLogger(bool isProcessExit)`. |
| `src/gpu_vendor.h` and DXGI adapter hook | Under Wine/Proton, optional unspoofing of `VendorId` (`0x10DE` back to `0x1002`) in `IDXGIAdapter::GetDesc*` for identified AMD hardware so downstream AMD SDKs initialize properly. | `IDXGIAdapter::GetDesc` (slot 8), `GetDesc1` (slot 10), `GetDesc2` (slot 11), `GetDesc3` (slot 18). |

## 3. Lifecycle invariants

### 3.1 Initialization and proxy chaining

`DllMain(DLL_PROCESS_ATTACH)` runs only `DisableThreadLibraryCalls`, `initSystemInfo`, and `installCrashLogger`, with zero `LoadLibrary*` calls.

On the first call to `CreateDXGIFactory*` or `D3D11CreateDevice*`, `syncConfigOnce()` runs inside `std::call_once`:

1. `PinSelfModuleOnce()` calls `GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, ...)` so an external module manager cannot unload EDPE while hooks or background threads remain live.
2. When `[Proxy] ChainDxgiDll` is set (or `[Proxy] AutoDiscover=1` finds a target) and `ReShadeDisableLoadingCheck` applies, EDPE calls `SetEnvironmentVariableW(L"RESHADE_DISABLE_LOADING_CHECK", L"1")` before `LoadLibraryExW`.
3. When either a third-party `dxgi` proxy or a local `d3d11.dll` is active, `PreloadCriticalSystemLibraries()` loads 14 system DLLs outside any graphics callback: `d3dcompiler_47.dll`, `advapi32.dll`, `user32.dll`, `gdi32.dll`, `shlwapi.dll`, `version.dll`, `dinput8.dll`, `hid.dll`, `setupapi.dll`, `cryptbase.dll`, `cryptnet.dll`, `msasn1.dll`, `wldp.dll`, and `devobj.dll`. Preloading maps them ahead of time so an external `LoadLibrary*` detour active during render callbacks cannot block lazy loads from another mod.
4. `installD3D11Hooks()` stores the original IAT pointers (`s_orig_d3d11`, `s_orig_d3d11_sc`) in module-scope atomics instead of function-local statics so `EdpeD3D11CreateDevice` and `EdpeD3D11CreateDeviceAndSwapChain` can forward to them.

### 3.2 Device and swapchain wrapping

All `ID3D11Device*` and `ID3D11DeviceContext*` equality checks in `src/d3d11_proxy.cpp`, `src/context_census.cpp` (`UiLayer::device()`, `s_linear_blit_pass->device()`), and `src/ui.cpp` go through a single helper:

```cpp
bool areEquivalentComObjects(IUnknown* a, IUnknown* b) noexcept;
```

The fast path checks `if (a == b) return true;` with zero overhead when no wrapper is present. Only when raw pointers differ does it query `IID_IUnknown` on both objects and compare the canonical `IUnknown*` pointers. This stops wrapped and unwrapped pointers for the same device (for example from 3Dmigoto, ReShade, or Special K) from triggering false secondary-device registration or per-frame `UiLayer::resize()` thrashing.

Context hooking keeps the existing `contextHookModeFor()` heuristic: if at least 75% of the first 96 vtable slots reside in verified `System32\d3d11.dll`, EDPE uses `HookMode::LiveCopy`; otherwise it selects `HookMode::InPlace` and logs the dominant wrapper module name.

`IDXGIFactory*` and `IDXGISwapChain*` hooking in `src/dxgi_observer.cpp` moves off the static `HookTable` copy and onto `edpe::VTableHook` (`InPlace` by default for swapchains and factories, or `LiveCopy` when no wrapper owns the table). The unsynchronized vptr swap inside `observedRelease()` is removed. Final swapchain destruction is tracked through `IDXGIObject::SetPrivateDataInterface` with a lightweight COM sentinel (`SwapChainLifetimeSentinel`) whose destructor DXGI runs once when the swapchain reference count reaches zero.

Two conflict guards apply at device and swapchain creation:

- If `SpecialK64.dll` is loaded, EDPE leaves `DXGI_SWAP_CHAIN_DESC` untouched (standing down Flip Model and WaitableSwapChain mutations) and logs a warning about Frame Generation and FPS limiter conflicts.
- If `nvapi64.dll` is present outside `System32`, NVAPI Reflex loads `System32\nvapi64.dll` explicitly via `LoadVerifiedSystemDll(L"nvapi64.dll")` instead of binding the local wrapper.

### 3.3 Per-frame pipeline order and state isolation

In `No-FG` mode, frames run in this order:
`Game + Chained D3D11 Shader Mod -> Scene + DSV #2 + MotionPass -> UpscalerBackend -> UiLayer (3-Layer Composite) -> EDPE ImGui (F5/F7) -> Chained DXGI Post-Processor (ReShade) -> External Overlays -> IDXGISwapChain::Present -> Single-Owner Pacing`.

In `FG-Active` mode, frames run in this order:
`Game + Chained D3D11 Shader Mod -> UpscalerBackend (HUD-less) -> UiLayer + FgUiPackPass + EDPE ImGui -> D3D11D3D12Bridge -> FG Backend (FSR FG / DLSS-G) -> D3D12ProxyPresenter (System32 dxgi.dll) -> D3D12-Aware Overlays -> IDXGISwapChain4::Present`. Because `observedPresent()` skips the D3D11 `Present` call while `presentedViaFgProxy` is true, a D3D11-chained ReShade stays paused during Frame Generation and does not corrupt optical flow.

`UiLayer::beginIntercept()` / `endIntercept()` and `beginHoloRemap()` / `endHoloRemap()` must restore `PS`, `cb13`, `BlendState`, `DepthStencilState`, `RTV`/`DSV`, and `Viewports`/`ScissorRects` without disturbing slots owned by external shader mods (in particular, EDPE never writes to `t120`). EDPE also never alters the clear value, format, or bind signature of `DSV #2` so external depth heuristics continue to detect it.

### 3.4 Resize, Alt-Tab, and device lost

EDPE hooks both `IDXGISwapChain::ResizeBuffers` (slot 13) and `IDXGISwapChain3::ResizeBuffers1` (slot 39). Before forwarding to `original(...)`, both hooks run the same release sequence:

1. Release all backbuffer RTV, SRV, and staging references in `UiOnResize(swap_chain)`.
2. Tear down shared interop resources in `FgRuntime::instance().onResize(swap_chain)`, including `D3D12ProxyPresenter::releaseBackBuffers()`.
3. Reset `FrameLimiter::instance().reset()` and `ContextCensusOnResize(swap_chain)` (including `UiLayer` and `HoloMotionMask`).
4. Forward to `original(...)`. If the call fails with `DXGI_ERROR_DEVICE_REMOVED` or `DXGI_ERROR_DEVICE_RESET`, log `GetDeviceRemovedReason()`, put `FgRuntime` and `UiLayer` into a suspended fail-open state, and skip further GPU calls on the lost device until a new device is created.

### 3.5 Shutdown teardown

`DllMain(DLL_PROCESS_DETACH)` branches on `lpvReserved`:

- When `lpvReserved != nullptr` (normal process exit), EDPE does not call `unhookAll()`, `VirtualProtect` on vtables, `FreeLibrary` on system or chained DLLs, or acquire mutexes that terminated threads might still hold. It only signals `DiscordRpc::requestStop()`, `UpdateChecker::requestStop()`, and a non-blocking `EdpeLogShutdown(false)`. `uninstallCrashLogger(true)` leaves `SetUnhandledExceptionFilter` alone because the module is pinned until the process terminates.
- When `lpvReserved == nullptr` (explicit `FreeLibrary`, such as in unit tests), EDPE runs full teardown (`station_opt::shutdown()`, `EngineHookManager::shutdown()`, `FrameLimiter::shutdown()`, `EdpeLogShutdown(true)`). `uninstallCrashLogger(false)` restores the previous exception filter only if `edpeUnhandledExceptionFilter` is still on top of the chain (`cur == &edpeUnhandledExceptionFilter`); if another mod installed a filter later, EDPE puts that filter back.

## 4. Proxy chain state machine and configuration

### 4.1 D3D11 and DXGI load state machine

```mermaid
stateDiagram-v2
    [*] --> Uninitialized : DllMain(PROCESS_ATTACH) [no LoadLibrary]
    Uninitialized --> ResolvingChain : First CreateDXGIFactory* / D3D11CreateDevice* (call_once)
    ResolvingChain --> ChainedActive : Valid target DLL != self & required export found
    ResolvingChain --> SystemFallback : Mode=Off / target missing / self-load / export missing (fail-open)
    ChainedActive --> NestedSystemBypass : Re-entrancy depth >= 2 (thread_local)
    NestedSystemBypass --> ChainedActive : ScopedDepth unwinds to depth == 1
    ChainedActive --> DeviceActive : Device & SwapChain wrapped (COM IUnknown identity)
    SystemFallback --> DeviceActive : Device & SwapChain wrapped
    DeviceActive --> Resizing : ResizeBuffers / ResizeBuffers1 (release all backbuffer refs)
    Resizing --> DeviceActive : SUCCEEDED(hr)
    Resizing --> DeviceLostFailOpen : DXGI_ERROR_DEVICE_REMOVED / RESET
    DeviceActive --> ProcessExitLeakSafe : DLL_PROCESS_DETACH (lpvReserved != null)
    DeviceLostFailOpen --> ProcessExitLeakSafe : DLL_PROCESS_DETACH (lpvReserved != null)
```

### 4.2 Load priority and recursion guards

DXGI chaining (`ChainDxgiDll`) resolves in this order:

1. If `[Proxy] ChainDxgiDll` is non-empty and not `Off`, resolve it relative to `EliteDangerous64.exe` (or use it as-is if absolute).
2. Otherwise, if `[Proxy] AutoDiscover=1`, probe `ReShade64.dll` and `dxgi_reshade.dll` in the game directory.
3. Reject self-loads by comparing canonical paths (`GetFullPathNameW` vs `GetModuleFileNameW`) and checking `HMODULE == selfMod`. On match, log a warning and fall back to `System32`.
4. Verify the target exports `CreateDXGIFactory1`. If not, call `FreeLibrary` and fall back to `System32`.
5. `t_dxgiFactoryDepth` guards re-entrancy: at `depth == 0`, EDPE runs `syncConfigOnce()` and forwards to `s_backendDxgi` at `depth = 1`. At `depth >= 1` (nested calls from a chained proxy or RenderDoc), EDPE calls verified `%SystemRoot%\System32\dxgi.dll` directly (using `ResolvePeExportRaw` for RenderDoc or `GetProcAddress` otherwise) and skips `ObserveDxgiFactory()`.

D3D11 cooperative forwarding (`ChainD3D11Dll`) resolves in this order:

1. `[Proxy] ChainD3D11Dll=Off` calls verified `System32\d3d11.dll` directly.
2. `[Proxy] ChainD3D11Dll=Auto` (default) inspects the saved original IAT target `s_orig_d3d11` via `GetModuleHandleExW(FROM_ADDRESS)`. If that module lives in the game directory and is neither `System32\d3d11.dll`, `renderdoc.dll`, nor `selfMod`, EDPE uses it as the chained D3D11 target.
3. `[Proxy] ChainD3D11Dll=<filename>` loads the named file via `LoadChainedDllChecked(L"d3d11.dll", filename, "D3D11CreateDevice")`.
4. `t_d3d11CreateDepth` guards re-entrancy: at `depth == 0`, EDPE forwards to the chained `d3d11.dll` at `depth = 1` and retries against `System32\d3d11.dll` if the chained call fails. At `depth >= 1` (when the chained `d3d11.dll` resolves `"d3d11.dll"` and re-enters EDPE's IAT hook), EDPE forwards straight to verified `System32\d3d11.dll` without re-running `hookShaderCreation()` or `processDeviceCreated()`.
5. `LoadVerifiedSystemDll(L"d3d11.dll")` guards against process-wide `LoadLibraryExW` redirects by comparing `GetModuleFileNameW(h)` against `GetSystemDirectoryW() + "\\d3d11.dll"`. If redirected, it locates the real mapped System32 module via `GetModuleHandleExW(UNCHANGED_REFCOUNT, sysPath)` or `CreateToolhelp32Snapshot(TH32CS_SNAPMODULE)`.
6. When an external DXGI wrapper and a local `d3d11.dll` are both active, EDPE installs a lightweight IAT hook for `LoadLibraryA/W/ExA/ExW` on the local `d3d11.dll`. For already-mapped system DLLs, it resolves them through `GetModuleHandleExA/W` (incrementing the refcount) without entering the external wrapper's `LoadLibrary*` detour.

### 4.3 `edpe.ini` defaults

```ini
[Proxy]
; Explicit path or filename for a chained dxgi.dll (e.g., ReShade64.dll). Empty = System32.
ChainDxgiDll=
; Auto-discover ReShade64.dll or dxgi_reshade.dll when ChainDxgiDll is empty (0 = Off, 1 = On).
AutoDiscover=0
; Set RESHADE_DISABLE_LOADING_CHECK=1 before loading ChainDxgiDll (Auto | Force | Off).
ReShadeDisableLoadingCheck=Auto
; Cooperative forwarding of D3D11CreateDevice* to a local d3d11.dll (Auto | <filename> | Off).
ChainD3D11Dll=Auto
; Under Wine/Proton, restore AMD VendorId (0x10DE -> 0x1002) in IDXGIAdapter::GetDesc* (Auto | Force | Off).
WineAmdVendorUnspoof=Auto

[HUD]
; UiLayer compatibility mode for third-party shader mods (Auto | Force | Off).
; Auto enables Tier-1 Context-Gated VS Fallback when a local d3d11.dll or d3dx.ini is detected.
ShaderModCompatMode=Auto
; Structural Pass 35 HUD classifier (0 = Off, 1 = On).
StructuralHudMatch=0
; Comma-separated 64-bit hex hashes of custom PS/VS shaders to force into UiLayer.
CustomPixelShaders=
CustomVertexShaders=
```

## 5. Diagnostics and logging

EDPE emits a one-time summary block in `edpe.log` following the `--- Section ---` convention parsed by `.github/scripts/parse_issue_logs.py`:

```text
--- Mod Ecosystem ---
Proxy Chain DXGI: ReShade64.dll (ReShadeDisableLoadingCheck=1)
Proxy Chain D3D11: d3d11.dll (cooperative=active, depthGuard=armed, d3dx.ini=yes)
Context Hook Mode: InPlace (dominantWrapper=ReShade64.dll, sys32Ratio=12/96)
SwapChain Hook: VTableHook (Present+ResizeBuffers+ResizeBuffers1)
HUD Compat Mode: Auto (Tier-1 VS Fallback=active, CustomPS=0, CustomVS=0)
NVAPI Binding: System32\nvapi64.dll (local wrapper bypassed=yes)
Detected Overlays: Steam, RTSS (warning: verify external FPS cap=0)
Special K: not detected
Linux Layers: Wine=0, MangoHud=0, vkBasalt=0, Gamescope=0
```

The `F5` overlay (Info / Diagnostics tab) shows compact status lines for `DXGI Chain`, `D3D11 Chain`, `HUD Compat`, `NVAPI`, and `Overlays / Pacing Conflicts`. When `RTSSHooks64.dll` or `SpecialK64.dll` is loaded alongside an active `FrameLimiter`, Reflex, Anti-Lag 2, or Frame Generation, the panel displays a non-blocking warning.

In `DEV=1` builds, a button/hotkey dumps all unmatched `(vsHash, psHash, blendHash, depthWriteMask, rtvFormat)` tuples observed during Pass 35 into `edpe.log` to speed up allowlist updates after game patches or new HUD themes. `DEV=1` also exposes counters for recursion bypasses (`d3d11DepthBypassCount`, `dxgiDepthBypassCount`) and `deviceIdentityFallbackHits` (how often `IUnknown` QI resolved a raw pointer mismatch).

## 6. Implementation roadmap

### Phase P0 (blocking correctness and baseline compatibility)

1. **P0.1 Cooperative `ChainD3D11Dll` and recursion guard** (`src/d3d11_proxy.cpp`, `src/system_dll.h`, `src/config.h`): move `s_orig_d3d11` and `s_orig_d3d11_sc` from function-local statics to module-scope atomics; implement `Auto | <filename> | Off`, `t_d3d11CreateDepth`, and fail-open fallback to `LoadVerifiedSystemDll(L"d3d11.dll")`.
2. **P0.2 COM device identity** (`src/d3d11_proxy.cpp`, `src/context_census.cpp`, `src/ui.cpp`): replace raw `ID3D11Device*` pointer comparisons (`==` / `!=`) with `areEquivalentComObjects()` using the `a == b` fast path.
3. **P0.3 Thread-safe `IDXGISwapChain` hooking and `ResizeBuffers1`** (`src/dxgi_observer.cpp`, `src/vtable_hook.h`): replace `HookTable` and unsynchronized `observedRelease()` with `edpe::VTableHook` and `SwapChainLifetimeSentinel` via `SetPrivateDataInterface`; hook slot 39 (`ResizeBuffers1`) with full backbuffer resource teardown.
4. **P0.4 Safe `DLL_PROCESS_DETACH` and module pinning** (`src/dllmain.cpp`, `src/crash_logger.cpp`, `src/system_dll.h`): call `PinSelfModuleOnce()` during primary init; separate `lpvReserved != nullptr` fast exit from `FreeLibrary` teardown; guard `SetUnhandledExceptionFilter` restoration.
5. **P0.5 ReShade chaining and local `d3d11.dll` coexistence** (`src/dxgi_proxy.cpp`, `src/dxgi_proxy.def`, `src/d3d11_proxy.cpp`): set `RESHADE_DISABLE_LOADING_CHECK=1`, forward `DXGIDeclareAdapterRemovalSupport` and `DXGIGetDebugInterface1`, run `PreloadCriticalSystemLibraries()`, and install the IAT `LoadLibrary*` bypass on the chained `d3d11.dll`.
6. **P0.6 Tier-1 Context-Gated VS Fallback in `UiLayer`** (`src/ui_layer.cpp`, `src/context_census.cpp`): for the 21 paired HUD vertex shaders (excluding world-shared shaders outside cockpit holo state), allow interception on a `psHash` miss only when Pass 35 is latched by at least one confirmed HUD draw, `DepthWriteMask == ZERO` (from `ContextShadowState`), `!isFrostedBackdrop`, and `ShaderModCompatMode` is active. Add a fallback path in `beginHoloRemap()` for modified hologram pixel shaders while preserving `cb13`.

### Phase P1 (ecosystem diagnostics, pacing guards, and Proton/DXVK)

1. **P1.1 Ecosystem diagnostics module** (`src/mod_compat.h`, `src/mod_compat.cpp`): emit `--- Mod Ecosystem ---` in `EdpeLog()` and surface status lines in the `F5` overlay.
2. **P1.2 Special K, RTSS, and local `nvapi64.dll` guards**: stand down `DXGI_SWAP_CHAIN_DESC` mutations when `SpecialK64.dll` is present, warn on dual FPS caps for RTSS/Special K, and pin Reflex to `LoadVerifiedSystemDll(L"nvapi64.dll")`.
3. **P1.3 Custom shader allowlist and `DEV=1` dumper**: wire `[HUD] CustomPixelShaders` and `CustomVertexShaders`, add the `DEV=1` Pass 35 unmatched-tuple dumper, and expose optional `StructuralHudMatch`.
4. **P1.4 Wine/Proton adapter unspoof and Linux layer logging**: implement `WineAmdVendorUnspoof=Auto` on `IDXGIAdapter::GetDesc*` and log `MANGOHUD`, `ENABLE_VKBASALT`, and `GAMESCOPE` states.

### Phase P2 (optional extended integration)

1. **P2.1 Optional ReShade Add-on bridge (`.addon64`)**: run ReShade effects during active Frame Generation (`D3D12ProxyPresenter`) without feeding post-processing into optical flow, with optional access to `DSV #2`.
2. **P2.2 Linux/SteamOS post-processing guide**: document `vkBasalt` as a post-Vulkan layer that works in both `No-FG` and `FG-Active` modes without DXGI/D3D11 proxy collisions.

## 7. Verification plan

### 7.1 Automated tests (CTest)

1. `tests/proxy_chaining_test.cpp` (new):
   - Self-load guard (`ChainDxgiDll` and `ChainD3D11Dll` pointing to self fall back to `System32`).
   - Missing target DLL or DLL lacking the required export fails open to `System32` without crashing.
   - Re-entrancy depth guard: a mock chained DLL calls back into `EdpeD3D11CreateDevice` / `EdpeCreateDXGIFactory1`, and depth >= 2 routes to `System32` without `STATUS_STACK_OVERFLOW`.
   - `RESHADE_DISABLE_LOADING_CHECK=1` behavior under `Auto`, `Force`, and `Off`.
2. `tests/com_identity_test.cpp` (new):
   - Two distinct COM wrapper objects delegating `QueryInterface(IID_IUnknown)` to the same underlying `IUnknown` return `true` from `areEquivalentComObjects()`; two independent objects return `false`; identical pointers hit the fast path without calling `QueryInterface`.
3. `tests/vtable_hook_test.cpp` (extended):
   - Multi-threaded stress test of `VTableHook` plus `SwapChainLifetimeSentinel` with concurrent `Release()` calls: zero races, zero use-after-free.
   - Interception of both `ResizeBuffers` (slot 13) and `ResizeBuffers1` (slot 39) with resource release verified before forwarding.
4. `tests/ui_layer_compat_test.cpp` (new):
   - Under `ShaderModCompatMode=Auto`, an unknown `psHash` on an allowlisted VS is intercepted when Pass 35 is latched and `DepthWriteMask == ZERO`, and skipped outside Pass 35, with `DepthWriteMask == ALL`, or on `isFrostedBackdrop`.
   - `beginHoloRemap()` and `endHoloRemap()` save and restore `cb13` and `PS` verbatim.
5. `tests/crash_logger_test.cpp` (extended):
   - Installing a third-party `SetUnhandledExceptionFilter` on top of EDPE: `uninstallCrashLogger(false)` preserves the newer filter, and `uninstallCrashLogger(true)` skips uninstallation on process exit.

### 7.2 Manual test matrix in *Elite Dangerous: Odyssey*

| # | Setup / Platform | Checks | Pass criteria |
| :-: | :--- | :--- | :--- |
| 1 | Windows: standalone EDPE (no third-party mods) | Launch, flight, station, `F5`/`F7` menus, Alt-Tab, exit | No FPS regression (within <= 0.5% measurement noise), zero errors in `edpe.log`, clean exit. |
| 2 | Windows: EDPE + EDHM (`d3d11.dll`) | Cockpit, custom HUD theme, 3D ship/target holograms, frosted glass panels, galaxy map, `F11` reload | EDHM theme active, crisp HUD in `UiLayer` without ghosting, aligned holograms, no dark-box artifacts. |
| 3 | Windows: EDPE + ReShade (`ChainDxgiDll=ReShade64.dll`) | Launch, `Home` menu, shaders + `Generic Depth`, Alt-Tab, resolution change, exit | ReShade loads with no manual env vars, no crash on `ResizeBuffers`/`ResizeBuffers1`, clean exit. |
| 4 | Windows: EDPE + EDHM + ReShade | Main menu tiles, cockpit, toggling `Home` and `F5`, Alt-Tab, exit | No black menu tiles (`IniParams` intact), custom HUD works alongside ReShade preset, zero crashes. |
| 5 | Windows: EDPE + FG (FSR FG / DLSS-G) + EDHM + Steam/Discord/RTSS | Flight with FG, optical flow around HUD, RTSS warning in `F5`, exit | No HUD interpolation artifacts, Steam/Discord overlays render above FG, RTSS/Special K warnings appear as expected, no crash on exit. |
| 6 | Windows: negative tests (missing `ChainDxgiDll`, self-load `ChainDxgiDll=dxgi.dll`, invalid `ChainD3D11Dll`) | Launch game, inspect `edpe.log` | Fail open to `System32`, game runs normally, clear warning logged. |
| 7 | Linux / Proton (DXVK): EDPE + EDHM (`WINEDLLOVERRIDES="dxgi,d3d11,d3dcompiler_47=n,b"`) + `vkBasalt` / `MangoHud` | Launch under Proton, verify AMD `VendorId`, check HUD and `edpe.log` | Cooperative `d3d11` works through DXVK, `WineAmdVendorUnspoof` reports expected vendor ID, `vkBasalt`/`MangoHud` appear in `--- Mod Ecosystem ---`. |
