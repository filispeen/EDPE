# Linux (Wine / Proton) & Simultaneous RenderDoc Research & Hardening

**Updated:** 2026-11-28 (initial research: 2026-11-20)  
**Scope:** Wine/Proton compatibility (DXVK, vkd3d-proton, dxvk-nvapi) and simultaneous RenderDoc capture/debugging for D3D11 reconstruction (DLSS/FSR/TAAv2) and Phases 13–15 (D3D11↔D3D12 interop, D3D12 proxy swapchain, AMD FSR FG, NVIDIA Streamline DLSS-G).  
**Baseline:** EDPE `feat/TAAv2` (including `v0.8.0` Phases 13–15, `CbMapBounce`, `gpu_vendor.h`, `atomic_file.h`, and Wine-safe compute shaders).

---

## 1. Evidence Classification

* **`VERIFIED`**: Directly inspected in EDPE source files (`src/`) and CTest unit tests (`tests/`).
* **`SDK-DOCUMENTED`**: Documented behavior of DXVK, vkd3d-proton, Wine/Proton, RenderDoc (`baldurk/renderdoc`), FidelityFX SDK, and NVIDIA Streamline.
* **`EXPERIMENTAL`**: Remaining live Linux/Proton + RenderDoc validation items.

---

## 2. Implemented Wine / Proton Hardening (`VERIFIED`)

All core compatibility gaps identified in the 2026-11-20 audit have been implemented and hardened in `src/`:

### 2.1 Runtime Detection, ABI & File I/O
* **MSVC Runtime ABI (`CMakeLists.txt`):** Compiles with `_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR` for compatibility with Wine/Proton builtin `MSVCP140.dll` and pre-14.40 VC++ runtimes.
* **Wine Detection & Input (`src/config.h`):** `isRunningUnderWine()` checks `GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr` and defaults `[Input] WrapDirectInputKeyboard=0` under Wine so remapped/virtual keys work reliably.
* **GPU Vendor Spoof Guard (`src/gpu_vendor.h`, `tests/gpu_vendor_test.cpp`):** `classifyGpuVendor()` checks adapter description before PCI `VendorId` and explicitly classifies DXVK's spoofed AMD device ID (`VendorId == 0x10DE && DeviceId == 0x1586` under Wine) as `GpuVendor::Amd`, preventing AMD GPUs under Proton (`DXVK_ENABLE_NVAPI=1` / Elite profile) from being misidentified as NVIDIA.
* **Wine-Safe Atomic File Writes (`src/atomic_file.h`, `tests/atomic_file_test.cpp`):** `replaceFileAtomicWithOps()` latches `g_posixRenameUnsupported` once when Wine refuses `FileRenameInfoEx` + `FILE_RENAME_FLAG_POSIX_SEMANTICS` (including the Wine quirk where `SetFileInformationByHandle` returns `FALSE` with `ERROR_SUCCESS`) and falls back cleanly to `MoveFileExW`.

### 2.2 Performance & Shader Compatibility under DXVK / vkd3d-proton
* **Adaptive CB `Map(WRITE_DISCARD)` Bounce Pool (`src/cb_map_bounce.h`, `tests/cb_map_bounce_test.cpp`):** Under DXVK, dynamic constant buffers live in uncached write-combined BAR memory (~100× slower CPU reads). `CbMapBounce` automatically activates under Wine (`[Pipeline] MapBounceMode=auto`), routing eligible constant-buffer maps through an 8-slot 64-byte-aligned cached RAM pool before a single sequential `memcpy` on `Unmap`.
* **Compute Shader Optimization & `isfinite` (`src/taa_pass.cpp`, `src/residual_flow_pass.cpp`, `src/motion_shader.h`):**
  * TAAv2 and `ResidualFlowPass` compile compute shaders with `D3DCOMPILE_OPTIMIZATION_LEVEL1` under Wine/Proton (`LEVEL3` on native Windows) to avoid DXVK/vkd3d-shader optimizer miscompilations.
  * `src/motion_shader.h` defines `#define isfinite(x) (abs(x) <= 3.402823e38)` because `vkd3d-shader` lacks SM4 `isfinite`.
* **Pass 53 & Built-In AA (`src/context_census.cpp`):** Scans PS slots `t0..t7`, preserves backbuffer UI when Pass 53 is missed under Proton (`stage=2` Present fallback), and blocks built-in FXAA/MLAA/SMAA during reconstruction.

### 2.3 Proxy Loading & D3D12 Interop Hygiene (`VERIFIED`)
* **System DLL Resolution (`src/system_dll.h`, `src/d3d12_bridge.cpp`):**
  * `LoadSystemDll` uses `GetSystemDirectoryW` + `LOAD_LIBRARY_SEARCH_SYSTEM32` (`WINEDLLOVERRIDES="dxgi=n,b"` mandatory so local `dxgi.dll` forwards to DXVK's `system32\dxgi.dll`).
  * `D3D11D3D12Bridge::initialize()` now uses **`LoadSystemDll(L"d3d12.dll")`** (resolving `vkd3d-proton`'s `system32\d3d12.dll` cleanly without mod-directory collisions), logs `wine_get_version()` on failure, and attaches `SetD3D12DebugName` labels (`EDPE_D3D12Bridge_Device`, `Queue`, `CmdList`, `EDPE_BridgeSharedTex_D3D12`).

---

## 3. Simultaneous RenderDoc Support (`VERIFIED`)

### 3.1 Windows & Linux/Proton Annotation Detection (`src/renderdoc_support.cpp`)
* **In-App API (`renderdoc.dll`):** Probes `GetModuleHandleW(L"renderdoc.dll")`, binds `RENDERDOC_GetAPI` (`1.0.0`–`1.7.0`), attaches `EDPE` metadata comments to `.rdc` captures via `SetCaptureFileComments`, and bypasses RenderDoc's internal `CreateDXGIFactory*`/`D3D11CreateDevice*` calls (`IsAddressInRenderDocModule`).
* **Linux / Proton Vulkan Capture Support (`VERIFIED` in `src/renderdoc_support.cpp`):**
  * `RenderDocBridge::areAnnotationsActive()` now checks `ENABLE_VULKAN_RENDERDOC_CAPTURE` and `DXVK_DEBUG` (`markers` token), plus `[RenderDoc] ForceAnnotations=1` in `edpe.ini`.
  * Consequently, EDPE emits `ID3DUserDefinedAnnotation` events (`EDPE: ColorPrep`, `DepthCopy`, `MotionPass`, `UpscaleEval`, `UiComposite`, `HudBloom`, `ImGuiOverlay`) and `WKPDID_D3DDebugObjectName` / `SetD3D12DebugName` labels into Linux `qrenderdoc` via `VK_EXT_debug_utils` even when Windows `renderdoc.dll` is absent.

### 3.2 Capture Workflows
* **Windows (Native D3D11):**
  1. Launch `EliteDangerous64.exe` from RenderDoc.
  2. Select **AMD FSR 3.1.2** (`Backend=2`) or **Native TAAv2** (`Backend=3`) — `NVSDK_NGX_D3D11_Init` is explicitly blocked under `renderdoc.dll` (`src/ngx_context.cpp`), and D3D12 Frame Generation proxy swapchain bypasses cleanly under Windows `renderdoc.dll` (cross-API shared handles unsupported in Windows RenderDoc replay).
  3. Set `[RenderDoc] EnableAnnotations=1` and `[Overlay] DEV=1` in `edpe.ini`.
* **Linux (Wine / Proton + DXVK / vkd3d-proton):**
  ```bash
  WINEDLLOVERRIDES="dxgi=n,b" ENABLE_VULKAN_RENDERDOC_CAPTURE=1 DXVK_DEBUG=markers %command%
  ```
  * Trigger capture via `F12` (or `PrintScreen`); `.rdc` files land in `/tmp/RenderDoc/`. Set `DXVK_ASYNC=0` if async pipeline compilation causes missing pipelines in captures.

---

## 4. Remaining Linux / Proton Validation Items (`EXPERIMENTAL`)

1. **DXVK ↔ vkd3d-proton Shared Handles & Fences:** Validate `d3d11_d3d12_bridge_test.exe` and `fg_integration_test.exe` under Proton (`VK_KHR_external_memory_win32` / `VK_KHR_external_semaphore_win32`), confirming whether `D3D11 -> D3D12` shared texture allocation works across formats or requires a `D3D12 -> D3D11` fallback on specific drivers.
2. **Phase 15 Streamline under Proton:** Validate `PROTON_ENABLE_NVAPI=1` + `vkd3d-proton` + `WINEHAGS=1` and confirm `sl::security::verifyEmbeddedSignature()` (`WinVerifyTrust`) behavior in minimal Wine prefixes (failing open cleanly if root CA certificates are absent).
