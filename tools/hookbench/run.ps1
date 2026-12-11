<#
Runs hookbench against the system DLLs and a set of EDPE builds, in interleaved order (every
configuration once per round), and writes one JSON line per phase to results.jsonl.

Each EDPE configuration gets its own folder under out\runs with hookbench.exe, the build's
dxgi.dll, and an edpe.ini that sets: no upscaler, no frame generation, DEV=0,
AutoSyncEliteConfig=0 (so Elite's own files are never touched), and the fast-path switches.

Standalone layout: everything lives in this repository. -BuildDir holds build folders (default:
the EDPE_DXGI CMake output dir, so a plain `cmake --build build` is enough for one-build runs);
named archives under <repo>\builds\<name> are for multi-build A/B. Results go to
tools\hookbench\out\<stamp>. FidelityFX DLLs for tier-2 are fetched by the repository's own
tools\fetch_ffx_dx11.py when absent.

Example:
  .\tools\hookbench\run.ps1                                   # system + current build dir dxgi.dll
  .\tools\hookbench\run.ps1 -BuildDir build             # explicit CMake build dir
  .\tools\hookbench\run.ps1 -Builds <sha>,<sha>          # named archives under builds\<name>
  python tools\hookbench\summarize.py out\<stamp>\results.jsonl
#>
[CmdletBinding()]
param(
    [string[]]$Builds = @(),
    # Build folders holding dxgi.dll, in interleaved order with the system baseline. Empty default:
    # auto-detected from -BuildDir (one config named 'current'). Named archives live under
    # <repo>\builds\<name>; a name that is also a folder under -BuildDir resolves there as well.
    # Builds that have the [Pipeline] DrawHookFastPath / UnmapFastPath switches. Empty = auto: every
    # selected build whose dxgi.dll contains DrawHookFastPath (same binary-grep class as the
    # probe) splits into -fp-on/-fp-off; a build without the switch runs once. Explicit list overrides.
    [string[]]$SwitchBuilds = @(),
    # Folder containing the freshly built dxgi.dll (the CMake binary dir, e.g. 'build' or
    # 'build-ninja'). Default: the newest existing build* dir at repo root that contains a
    # dxgi.dll (build-ninja and build are checked first). Used when -Builds is empty and also
    # as the lookup folder for names in -Builds.
    [string]$BuildDir = '',
    [int]$Rounds = 3,
    [int]$Frames = 300,
    [int]$Warmup = 60,
    [int[]]$Jitter = @(0, 1),
    [string]$Phases = 'mixed,draw,map,sampler,rt',
    # Buffer mix for Map/Unmap work, e.g. 'cbSmall=60,cbMid=30,vertex=10' (see hookbench --mix). Empty = default.
    [string]$Mix = '',
    # EDPE scene capture to replay for the parsed buffer kinds (see hookbench --replay). Empty = synthetic content.
    [string]$Replay = '',
    # Tier 2: run with the FSR 4 backend (Backend=4, Performance) and ask EDPE to install its draw hooks
    # (needs a build whose dxgi.dll exports EDPE_BeginDrawHooksForTest; the capability probe degrades an
    # export-less build to tier-1 - renamed '-tier1(no-export)', loud on stdout). The FidelityFX and
    # D3D12 DLLs are copied from -FfxDir.
    [switch]$Tier2,
    # ini [Upscaler] Backend value: 0=None (bypass), 1=NvidiaDlss, 2=AmdFsr (FSR 3.1),
    # 3=Taa (Modded TAA, reactive ON, no FFX DLLs), 4=BasicTaa. Overrides -Tier2's implicit 4.
    [int]$Backend = -1,
    # Force hookbench --draw-hooks 1 even without -Tier2 (reactive-on runs at Backend=2/3 need
    # the draw hooks so EDPE observes scene color/depth and reconstruction runs).
    [switch]$DrawHooks,
    # --bridge 1: EDPE's DRED proof against a hookbench-DRED-injected dxgi.dll. Build the
    # proxy first with tools\hookbench\apply_dred_hook.py <tree> (injects the DRED hook;
    # non-injected builds exit 8 named - loud, never silent). Writes [Test] Dred=1 to the
    # run-dir ini (the injected hook reads it; absent section = DRED off).
    [switch]$Bridge,
    # hookbench --scene-draws F: share of render-target blocks bound with the scene depth buffer.
    # Default 1.0 in hookbench; pass <1 to exercise the non-scene-RT path.
    [double]$SceneDraws = -1,
    # hookbench --scene-mrt 1: emulate Cobra's main-scene pass (4-MRT G-buffer + R32G8X24_TYPELESS
    # depth, then backbuffer RTV0 with no DSV) so EDPE observes scene color/depth and reconstruction
    # runs game-free. Meaningful only with -DrawHooks (EDPE_BeginDrawHooksForTest) and a
    # reactive-on -Backend (2/3); without them the flag is forwarded but nothing observes it.
    [switch]$SceneMrt,
    [string]$FfxDir = '',
    # [Pipeline] MapBounceMode values to compare (auto, on, off). Each EDPE configuration runs once per value.
    [string[]]$MapBounce = @(),
    # [Pipeline] DepthStencilTracking values to compare (1, 0). Each EDPE configuration runs once per value.
    [int[]]$DsTracking = @(),
    # Scene preset passed to hookbench (day, night); see hookbench --preset. Default day: the current AMD
    # driver crashes minimal invocations (no preset) with 0xC0000005, so the safe shape is always default.
    [string]$Preset = 'day',
    # Present-mode capture: run hookbench long enough for PresentMon to record the present path
    # (Hardware: Independent Flip vs Composed: Copy with GPU GDI) and score it with
    # present_mode_timeline.py. Catches the present-mode regression without launching Elite.
    [switch]$Capture,
    # PresentMon executable. Default: discovered (PATH, AMD Adrenalin, winget/Intel candidates);
    # explicit param overrides. Unresolved stays empty so capture skips with a named warning.
    [string]$PresentMon = '',
    # Seconds hookbench stays on screen while PresentMon records, when -Capture is set.
    [int]$CaptureSeconds = 12,
    # With -Capture: pass --fg-cycle N to hookbench so it creates/destroys an overlay child every N frames,
    # approximating FG teardown. 0 = no stub (baseline present-path only).
    [int]$CaptureFgCycle = 0,
    # With -Capture: pass --fg-present N to hookbench so it arms EDPE's real FG runtime (EDPE_TestFgPresent)
    # on its swapchain every N frames and tears it down, exercising the actual D3D12 proxy presenter lifecycle
    # game-free. Needs a build whose dxgi.dll exports EDPE_TestFgPresent; on an export-less build the FG
    # request is dropped to 0 per config (loud on stdout, recorded in capture-status JSON) so the baseline
    # present-path capture still runs.
    [int]$CaptureFgPresent = 0,
    # Self-test: run 3 short captures (system no-FG, -BuildDir no-FG, -BuildDir with-FG) to validate the
    # harness is healthy before real measurements. Checks that all three produce CSVs, FG config shows
    # fgPresent:true, and no hang. Exits non-zero if any failed.
    [switch]$SelfTest,
    [string]$OutDir = ''
)
$ErrorActionPreference = 'Stop'
if ($Builds.Count -eq 1 -and $Builds[0] -match ',') { $Builds = $Builds[0] -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ } }
if ($SwitchBuilds.Count -eq 1 -and $SwitchBuilds[0] -match ',') { $SwitchBuilds = $SwitchBuilds[0] -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ } }
$root = Resolve-Path (Join-Path $PSScriptRoot '..\..')

# Build-dir auto-detect: explicit -BuildDir wins; else the newest CMake binary dir at repo root
# containing a dxgi.dll. 'build-ninja' and 'build' (the documented generator folders) are checked
# first, newest of those; then any other build* dir, newest first - newest-first makes the pick
# deterministic instead of Get-ChildItem order. An explicit -BuildDir is normalized to an absolute
# path even when it already contains dxgi.dll, so Resolve-BuildDll and the precheck below never
# join a relative path against the wrong $root (the caller's cwd is not the repo root).
function Find-BuildDir([string[]]$names) {
    $found = @()
    foreach ($n in $names) {
        $d = Join-Path $root $n
        if (Test-Path $d) { $found += Get-Item $d }
    }
    return @($found | Sort-Object LastWriteTime -Descending)
}
if (-not $BuildDir) {
    foreach ($d in (Find-BuildDir @('build-ninja', 'build'))) {
        if (Test-Path (Join-Path $d.FullName 'dxgi.dll')) { $BuildDir = $d.FullName; break }
        foreach ($cfg in @('Release', 'RelWithDebInfo', 'Debug')) {
            if (Test-Path (Join-Path $d.FullName "$cfg\dxgi.dll")) { $BuildDir = Join-Path $d.FullName $cfg; break }
        }
        if ($BuildDir) { break }
    }
    if (-not $BuildDir) {
        $others = @(Get-ChildItem $root -Directory -Filter 'build*' -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -notin @('build-ninja', 'build') } | Sort-Object LastWriteTime -Descending)
        foreach ($d in $others) {
            if (Test-Path (Join-Path $d.FullName 'dxgi.dll')) { $BuildDir = $d.FullName; break }
            foreach ($cfg in @('Release', 'RelWithDebInfo', 'Debug')) {
                if (Test-Path (Join-Path $d.FullName "$cfg\dxgi.dll")) { $BuildDir = Join-Path $d.FullName $cfg; break }
            }
            if ($BuildDir) { break }
        }
    }
} else {
    $explicit = $BuildDir
    if (-not [System.IO.Path]::IsPathRooted($explicit)) { $explicit = Join-Path $root $explicit }
    $BuildDir = (Resolve-Path $explicit -ErrorAction SilentlyContinue).Path
    if (-not $BuildDir) { throw "-BuildDir '$explicit' does not exist" }
    # Multi-config generators keep the DLL in a per-config subfolder; prefer Release.
    if (-not (Test-Path (Join-Path $BuildDir 'dxgi.dll'))) {
        foreach ($cfg in @('Release', 'RelWithDebInfo', 'Debug')) {
            if (Test-Path (Join-Path $BuildDir "$cfg\dxgi.dll")) { $BuildDir = Join-Path $BuildDir $cfg; break }
        }
    }
}

# Build name -> dxgi.dll folder. 'current' (and any name matching an explicit -BuildDir's
# folder) is the build dir itself. Every other name MUST be a staged archive under
# <repo>\builds\<name>: if it is not, return '' and the precheck fails named. Never fall back
# to the build dir for an unknown name - that would measure the current build under a wrong
# label, silently.
function Resolve-BuildDll([string]$name) {
    if ($name -eq 'current') {
        if ($BuildDir -and (Test-Path (Join-Path $BuildDir 'dxgi.dll'))) { return $BuildDir }
        return ''
    }
    if ($BuildDir -and ((Split-Path $BuildDir -Leaf) -eq $name) -and (Test-Path (Join-Path $BuildDir 'dxgi.dll'))) { return $BuildDir }
    $arch = Join-Path $root "builds\$name\dxgi.dll"
    if (Test-Path $arch) { return (Split-Path $arch -Parent) }
    return ''
}

# Default -Builds: the freshly built dxgi.dll in -BuildDir as one config named 'current'.
if ($Builds.Count -eq 0) {
    if ($BuildDir -and (Test-Path (Join-Path $BuildDir 'dxgi.dll'))) { $Builds = @('current') }
}

# Gate order: missing exe and running Elite fail before build resolution - they are the two
# conditions no configuration can work around. The exe is resolved newest-first across bin\ here,
# -BuildDir and the CMake binary dirs at repo root ('build-ninja', 'build' plus any other dir
# whose own name or a Release/RelWithDebInfo/Debug subfolder holds a dxgi.dll - the config-
# folder probe, not a recursive scan, so huge trees stay cheap). A stale bin\ copy must not beat
# a fresh CMake output; the search must cover -BuildDir even when it is not named build*, else
# callers that stage the exe outside bin\ (bisect-step.ps1, test_gates.ps1) hit the exe hint
# before reaching the build precheck.
$BuildDir = [string]$BuildDir  # stays '' when neither given nor auto-detected
function Find-BuildDllDirs {
    $dirs = @()
    foreach ($d in (Get-ChildItem $root -Directory -Filter 'build*' -ErrorAction SilentlyContinue)) {
        if (Test-Path (Join-Path $d.FullName 'dxgi.dll')) { $dirs += $d.FullName; continue }
        foreach ($cfg in @('Release', 'RelWithDebInfo', 'Debug')) {
            if (Test-Path (Join-Path $d.FullName "$cfg\dxgi.dll")) { $dirs += (Join-Path $d.FullName $cfg); break }
        }
    }
    return $dirs
}
$exeDirs = @((Join-Path $PSScriptRoot 'bin'), $BuildDir) + @(Find-BuildDllDirs)
$exeCandidates = @()
foreach ($d in $exeDirs) {
    if (-not $d) { continue }
    # '', config subfolders, AND tools\hookbench: Ninja places target outputs under the source
    # dir (build-ninja\tools\hookbench\hookbench.exe) even with RUNTIME_OUTPUT_DIRECTORY set on
    # some generator versions, while NMake puts them flat at the build root. Missing the nested
    # path fails the exe gate on a fully built Ninja tree (caught in merge simulation).
    foreach ($sub in @('', 'Release', 'RelWithDebInfo', 'Debug', 'tools\hookbench')) {
        $c = if ($sub) { Join-Path (Join-Path $d $sub) 'hookbench.exe' } else { Join-Path $d 'hookbench.exe' }
        if (Test-Path $c) { $exeCandidates += Get-Item $c }
    }
}
$exe = if ($exeCandidates.Count -gt 0) { ($exeCandidates | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName } else { '' }
if (-not $exe) { throw "build hookbench first: cmake --build <build-dir> --target hookbench -DEDPE_BUILD_PROBES=ON" }
if (Get-Process EliteDangerous64 -ErrorAction SilentlyContinue) { throw 'Elite is running; close it first.' }

# SelfTest: override params to run 3 short captures validating the harness.
if ($SelfTest) {
    Write-Host "=== SELFTEST: validating capture harness ===" -ForegroundColor Cyan
    $Capture = $true
    if (-not $BuildDir) { throw "SELFTEST: no build dir with dxgi.dll (pass -BuildDir or run cmake --build)" }
    $Builds = @('system', 'current')
    $Rounds = 1
    $CaptureSeconds = 5
    # First run (system) no FG, second run (current build) with FG. Handled in the config loop below.
}

# SelfTest pass/fail tracking (A1): -SelfTest must exit non-zero when any capture fails or the
# FG-requested config never arms FG. Set inside the capture loop; checked at script end.
$stPass = $true
$stFgArmed = $false

# No builds at all (no -Builds, no build dir with dxgi.dll): the sweep would silently run the
# system baseline only. Fail named instead - a sweep without an EDPE config measures nothing.
if ($Builds.Count -eq 0) { throw "no builds to measure: pass -Builds or -BuildDir (or build EDPE_DXGI into build-ninja/build)" }

# A capture sweep must not orphan hookbench.exe or PresentMon: a leftover hookbench locks its own exe
# (Copy-Item fails on the next run) and a leftover PresentMon holds the ETW session.
# Kill only our OWN stray hookbench up front: it locks its own exe, so a leftover blocks this run. Do NOT kill
# PresentMon globally here — that would nuke a parallel user's capture. Each capture uses a unique session name
# and presentmon_run.ps1 tears its own session down by name, so global PresentMon cleanup is neither needed nor
# safe. A stray PresentMon from an interrupted run is cleared by the wrapper's --terminate_existing_session on
# the next matching-name run, or manually via logman if it wedges.
function Stop-HookbenchStrays { Get-Process hookbench -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$PSScriptRoot*" } catch { $false } } | Stop-Process -Force -ErrorAction SilentlyContinue }
if ($Capture) { Stop-HookbenchStrays }
if (-not $OutDir) {
    $OutDir = Join-Path $PSScriptRoot ("out\" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
New-Item -ItemType Directory -Force $OutDir | Out-Null
$OutDir = (Resolve-Path $OutDir).Path
if ($Replay) { $Replay = (Resolve-Path $Replay).Path }
$results = Join-Path $OutDir 'results.jsonl'
# Run-scoped capture root: staged dirs live under $OutDir (out\<stamp>\runs\), so each run
# owns one tree, prunable with its OutDir. A shared out\runs let stale capture-status jsons
# from prior runs prop up the -SelfTest -Bridge gate when this run's captures skipped (the
# validator cannot tell old from new) - the stale-evidence twin of B3. A caller-supplied
# -OutDir (bisect-step.ps1, test_gates.ps1) nests its runs inside its own dir too: no
# unbounded out\runs\<caller-leaf> accumulation - pass a fresh or dedicated directory,
# staged run dirs land under <OutDir>\runs\. Pruned once, after ALL gates (below).
$work = Join-Path $OutDir 'runs'
# FFX is only consumed when tier-2/FG is active (New-RunDir's copy condition and the FG
# preflight). Discovering it on a tier-1 run would cost time and, when absent, throw before
# any launch - a tier-1 sweep must work without FidelityFX on the machine.
$needFfx = $Tier2 -or ($Backend -gt 0) -or $SceneMrt -or ($CaptureFgPresent -gt 0) -or $Bridge
# --bridge: factory-path proof REQUIRES the agility D3D12 runtime staged (principle 5/Q4);
# -Bridge forces staging. After staging, log which DRED path the run takes - never silently lost.
# Resolve-FfxDir: find a folder with the FFX DLLs (EDPE_TEST_DIR, external\FidelityFX). The
# upscaler DLL is required for tier-2/FG runs; the FG-FG DLL is checked at its copy site.
function Resolve-FfxDir {
    $cands = @()
    if ($env:EDPE_TEST_DIR) { $cands += Join-Path $env:EDPE_TEST_DIR 'builds' }
    $cands += (Join-Path $root 'external\FidelityFX')
    foreach ($cand in $cands) {
        if (Test-Path (Join-Path $cand 'amd_fidelityfx_upscaler_dx12.dll')) { return $cand }
        $newest = Get-ChildItem $cand -Directory -ErrorAction SilentlyContinue |
            Where-Object { Test-Path (Join-Path $_.FullName 'amd_fidelityfx_upscaler_dx12.dll') } |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($newest) { return $newest.FullName }
    }
    return ''
}
if ($needFfx -and -not $FfxDir) {
    # FidelityFX DLLs for tier-2/FG: EDPE's own fetcher puts them under external\FidelityFX.
    # FfxDir accepts a folder containing amd_fidelityfx_upscaler_dx12.dll; the fetcher is the
    # documented way to populate it. EDPE_TEST_DIR (driver-harness convention) is honored too.
    $FfxDir = Resolve-FfxDir
    if (-not $FfxDir) { throw "tier-2/FG/-Bridge run needs FidelityFX DLLs (checked external\FidelityFX, EDPE_TEST_DIR\builds); run tools\fetch_ffx_dx11.py or pass -FfxDir." }
}

# PresentMon discovery (explicit param wins): PATH command, AMD Adrenalin bundle, winget/Intel candidates.
# First existing file wins; none found leaves $PresentMon empty and the capture skip warning fires
# per config in the round loop.
function Resolve-PresentMon {
    $cmd = Get-Command presentmon -ErrorAction SilentlyContinue | Where-Object { $_.SourceType -eq 'Path' } | Select-Object -First 1
    if ($cmd -and (Test-Path $cmd.Source -PathType Leaf)) { return $cmd.Source }
    foreach ($p in @(
        'C:\Program Files\AMD\CNext\CNext\PresentMon-x64.exe',
        "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\Intel.PresentMon_Microsoft.Winget.Source_8wekyb3d8bbwe\PresentMon-x64.exe",
        'C:\Program Files\Intel\Presentation Service\PresentMon-x64.exe',
        'C:\Program Files\Intel\PresentMon\PresentMon-x64.exe')) {
        if (Test-Path $p -PathType Leaf) { return $p }
    }
    foreach ($p in (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Filter 'Intel.PresentMon*' -Directory -ErrorAction SilentlyContinue)) {
        $found = Get-ChildItem $p.FullName -Recurse -Filter 'PresentMon-x64.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($found) { return $found.FullName }
    }
    return ''
}
if (-not $PresentMon) { $PresentMon = Resolve-PresentMon }
$backend = if ($Backend -ge 0) { $Backend } elseif ($Tier2) { 4 } else { 0 }

function New-RunDir([string]$name, [string]$build, [int]$draw, [int]$unmap, [string]$mb = 'auto', [int]$ds = 1) {
    $dir = Join-Path $work $name
    New-Item -ItemType Directory -Force $dir | Out-Null
    Copy-Item $exe $dir -Force
    if ($build) {
        $src = Resolve-BuildDll $build
        if (-not $src) { throw "build '$build': no dxgi.dll under builds\$build or -BuildDir" }
        Copy-Item (Join-Path $src '*.dll') $dir -Force
        if ($needFfx) {
            Copy-Item (Join-Path $FfxDir 'amd_fidelityfx_*.dll') $dir -Force
            # Guard the D3D12 folder copy: FfxDir may not carry it (a tier-1-only FFX fetch), and
            # Copy-Item -Recurse nests D3D12\D3D12 on reruns when the destination already exists.
            # Remove the destination first, then copy only when the source is present.
            $d3d12Src = Join-Path $FfxDir 'D3D12'
            if (Test-Path $d3d12Src) {
                $d3d12Dst = Join-Path $dir 'D3D12'
                if (Test-Path $d3d12Dst) { Remove-Item -Recurse -Force $d3d12Dst }
                Copy-Item $d3d12Src $d3d12Dst -Recurse -Force
            }
        }
        # Bridge-mode gate AFTER all staging (including the $needFfx D3D12 copy above): on a fresh
        # run dir the check ran before the copy and always printed 'system' even with agility
        # staged. Name the DRED path per run dir - factory when agility staged, system otherwise.
        # Factory coverage is never silently lost (card step 3 / Q4).
        if ($Bridge) {
            $dp = Get-DredPath $dir
            # Console only at this site (staging-time fact, before any run log exists); the
            # per-launch line in the sweep branch repeats it into $runLog, the artifact.
            $msg = if ($dp -eq 'factory') { 'bridge DRED path: factory (D3D12\D3D12Core.dll staged)' } else { 'bridge DRED path: system (no agility D3D12Core.dll staged - system-runtime proof only)' }
            Write-Host $msg
        }
        # NOTE: plain DrawHook= has no reader in any EDPE ref (audited 2026-12) and $dh was
        # never interpolated into the ini below - dead fallback, removed. Tier-2 requests on a
        # build without EDPE_BeginDrawHooksForTest degrade to tier-1 before this point (the
        # capability probe strips the flags), so the ini here is always tier-consistent.
        $ini = @"
[Upscaler]
Backend=$backend
Mode=4
Sharpness=0.00
AutoSyncEliteConfig=0
[FrameGeneration]
Backend=0
[Overlay]
DEV=0
[Pipeline]
DrawHookFastPath=$draw
UnmapFastPath=$unmap
MapBounceMode=$mb
DepthStencilTracking=$ds
"@
        if ($Bridge) { $ini += "`n[Test]`nDred=1" }
        Set-Content -Path (Join-Path $dir 'edpe.ini') -Value $ini -Encoding ascii
    } else {
        Get-ChildItem $dir -Filter *.dll | Remove-Item -Force
    }
    return $dir
}

# Configuration list: name, build, switches. Auto-detect fast-path switch builds when -SwitchBuilds
# was not passed at all (empty default). An explicit empty array (-SwitchBuilds @()) disables the
# split: bisect-step.ps1 and test_gates.ps1 pass @() to keep labels stable ('current', not split
# into 'current-fp-on'/'-fp-off'). $PSBoundParameters distinguishes the two cases.
if (-not $PSBoundParameters.ContainsKey('SwitchBuilds')) {
    # Auto-detect fast-path switch builds (empty -SwitchBuilds): binary grep, same class as the
    # export probe below - a match means the ini key name exists in the build; builds without it run once.
    $SwitchBuilds = @($Builds | Where-Object {
        $src = Resolve-BuildDll $_
        $dll = if ($src) { Join-Path $src 'dxgi.dll' } else { '' }
        $dll -and (Test-Path $dll) -and (Select-String -Path $dll -Pattern 'DrawHookFastPath' -SimpleMatch -Quiet -ErrorAction SilentlyContinue)
    })
}
$configs = @([pscustomobject]@{ Name = 'system'; Build = ''; Draw = 1; Unmap = 1 })
foreach ($b in $Builds) {
    if ($SwitchBuilds -contains $b) {
        $configs += [pscustomobject]@{ Name = "$b-fp-on"; Build = $b; Draw = 1; Unmap = 1 }
        $configs += [pscustomobject]@{ Name = "$b-fp-off"; Build = $b; Draw = 0; Unmap = 0 }
    } else {
        $configs += [pscustomobject]@{ Name = $b; Build = $b; Draw = 1; Unmap = 1 }
    }
}

# SelfTest: build a custom config list with per-config FG toggle.
if ($SelfTest) {
    $configs = @(
        [pscustomobject]@{ Name = 'system'; Build = ''; Draw = 1; Unmap = 1; FgPresent = 0 },
        [pscustomobject]@{ Name = 'current-nofg'; Build = 'current'; Draw = 1; Unmap = 1; FgPresent = 0 },
        [pscustomobject]@{ Name = 'current-fg'; Build = 'current'; Draw = 1; Unmap = 1; FgPresent = 480 }
    )
}

if ($MapBounce.Count -gt 0) {
    $expanded = @()
    foreach ($c in $configs) {
        if (-not $c.Build) { $expanded += $c; continue }
        foreach ($m in $MapBounce) {
            $expanded += [pscustomobject]@{ Name = "$($c.Name)-mb-$m"; Build = $c.Build; Draw = $c.Draw; Unmap = $c.Unmap; Mb = $m }
        }
    }
    $configs = $expanded
}
if ($DsTracking.Count -gt 0) {
    $expanded = @()
    foreach ($c in $configs) {
        if (-not $c.Build) { $expanded += $c; continue }
        foreach ($v in $DsTracking) {
            $o = $c.PSObject.Copy()
            $o.Name = "$($c.Name)-ds-$v"
            $o | Add-Member Ds $v -Force
            $expanded += $o
        }
    }
    $configs = $expanded
}

# Precheck: every non-empty Build must resolve to a dxgi.dll before any launch (runs after the
# SelfTest override so it sees the final config list). Empty Build = system config (no dll staged).
# A name that is neither an archive under builds\<name> nor present in -BuildDir fails named here.
foreach ($c in $configs) {
    if (-not $c.Build) { continue }
    if (-not (Resolve-BuildDll $c.Build)) { throw "config '$($c.Name)': build '$($c.Build)' has no dxgi.dll (not under builds\$($c.Build), not in -BuildDir '$BuildDir')" }
}

# Capability probe (graceful degradation): tier-2 requests (-DrawHooks/-Tier2) need
# EDPE_BeginDrawHooksForTest in the build's dxgi.dll. Master builds do not export it yet
# (arrives with the FG-teardown work), so instead of aborting the sweep we DEGRADE each
# export-less config to tier-1: draw hooks and scene-mrt are stripped from its launch, the
# config is renamed '-tier1(no-export)', and every record it writes carries that name. Degrading
# must stay LOUD in the artifacts - a silent downgrade would compare tier-1 numbers against
# tier-2 labels. The grep was cross-checked against dumpbin export
# tables over every archived dxgi.dll: no ordinal-only misses, no false positives.
# -SimpleMatch: a regex '.' would match any byte and could pass a corrupted name.
$exportCache = @{}
function Test-BuildExport([string]$build, [string]$name) {
    $key = "$build|$name"
    if ($exportCache.ContainsKey($key)) { return $exportCache[$key] }
    $src = Resolve-BuildDll $build
    if (-not $src) { return $false }  # precheck above already threw for checked classes
    $has = [bool](Select-String -Path (Join-Path $src 'dxgi.dll') -Pattern $name -SimpleMatch -Quiet -ErrorAction SilentlyContinue)
    $exportCache[$key] = $has
    return $has
}
# Bridge marker probe (UTF-16LE byte-exact, one owner). 'EDPE DRED:' lives only in the
# injected hook's wchar_t literals, stored as UTF-16LE; a narrow Select-String pattern never
# matches wide bytes (hookbench.cpp's own probe comment says so). Re-encode both sides to
# Latin1 (byte-preserving) and compare ordinally - the idiom this file used inline before it
# was factored here. Precheck and capture-status truth both call this: two encodings for one
# fact is how a diagnostic starts lying.
function Test-DredInjected([string]$path) {
    # Reads the full file into memory: call only on dxgi.dll-sized binaries (~13 MB), not on
    # arbitrary large files. The two callers (precheck, capture-status) both pass dxgi.dll.
    try {
        $bytes = [IO.File]::ReadAllBytes($path)
        $hay = [Text.Encoding]::GetEncoding(28591).GetString($bytes)
        $needle = [Text.Encoding]::GetEncoding(28591).GetString([Text.Encoding]::Unicode.GetBytes('EDPE DRED:'))
        return $hay.IndexOf($needle, [StringComparison]::Ordinal) -ge 0
    } catch { return $false }
}
# Factory-vs-system DRED path (one owner): factory when the agility runtime is staged in the
# run dir, system otherwise. Three sites used to copy this test; a rename of the agility
# layout broke two silently.
function Get-DredPath([string]$dir) {
    if (Test-Path (Join-Path $dir 'D3D12\D3D12Core.dll')) { 'factory' } else { 'system' }
}
if ($DrawHooks -or $Tier2) {
    foreach ($c in $configs) {
        if (-not $c.Build) { continue }  # system config never runs tier-2
        if (-not (Test-BuildExport $c.Build 'EDPE_BeginDrawHooksForTest')) {
            $c | Add-Member Tier2Ok $false -Force
        } else {
            $c | Add-Member Tier2Ok $true -Force
        }
    }
} else {
    foreach ($c in $configs) { $c | Add-Member Tier2Ok $false -Force }
}

# Bridge precheck BEFORE any staging: it probes the SOURCE build dlls via Resolve-BuildDll,
# so it needs no staged dirs - and staging must not run before a gate that can throw under
# -SelfTest (T4 caught staging-then-prune wiping $work; the mirror defect is gating after
# side effects). Loud precheck (never silent): the DRED code must be INJECTED into each
# build's dxgi.dll (tools\hookbench\apply_dred_hook.py on the tree before cmake --build).
# String-probe the binary for the 'EDPE DRED:' log marker (UTF-16LE bytes). A miss names
# the build and fails SelfTest; without -SelfTest hookbench's --bridge exit 8 stays the
# hard gate at launch.
if ($Bridge) {
    foreach ($c in $configs) {
        if (-not $c.Build) { continue }  # system config never bridges
        $dll = Join-Path (Resolve-BuildDll $c.Build) 'dxgi.dll'
        if (-not (Test-DredInjected $dll)) {
            Write-Host "NOTE: bridge: build '$($c.Build)' dxgi.dll carries no DRED code - run tools\hookbench\apply_dred_hook.py on its tree and rebuild (--bridge exits 8 at launch)"
            if ($SelfTest) { throw "bridge self-test: build '$($c.Build)' dxgi.dll is not DRED-injected (apply_dred_hook.py + rebuild)" }
        }
    }
}

# Prune this run's own staged dirs HERE - after EVERY throwing gate (build/exe/FFX/export
# probes, the bridge precheck above), before any New-RunDir stages into $work. Once, not
# per config: inside the loop it re-ran on every iteration and a future skip path could
# bypass it. A run that dies at any gate leaves the prior same-stamp run's evidence intact
# (a resumed -OutDir starts from zero captures, never before a gate). Keep new throwing
# gates ABOVE this line: pruning after staging was the T4 defect - the run wiped its own
# staged dirs and died at Push-Location. The tier-2 degrade below only renames configs
# (no throw, no $work write), so it is safe under the prune.
if (Test-Path $work) { Get-ChildItem $work -Directory | ForEach-Object { Remove-Item -Recurse -Force $_.FullName } }

foreach ($c in $configs) {
    if (($DrawHooks -or $Tier2) -and $c.Build -and $c.PSObject.Properties['Tier2Ok'] -and -not $c.Tier2Ok) {
        # Degrade: strip tier-2 requests from this config and mark the name. The label is what
        # summarize.py groups by, so a degraded run can never masquerade as tier-2 evidence.
        # Only tier-2 REQUESTS degrade: a plain sweep (no -DrawHooks/-Tier2) runs everything it
        # asks for, so nothing is downgraded and no rename happens. One loud line per degraded
        # config, once (not per round): the name change is visible in every artifact too.
        Write-Host "SKIP tier-2 $($c.Name): build '$($c.Build)' lacks EDPE_BeginDrawHooksForTest - degrading to tier-1"
        $c | Add-Member Name "$($c.Name)-tier1(no-export)" -Force
        $c | Add-Member SkipReason 'EDPE_BeginDrawHooksForTest missing' -Force
    } else {
        $c | Add-Member SkipReason '' -Force
    }
    $mb = if ($c.PSObject.Properties['Mb']) { $c.Mb } else { 'auto' }
    $ds = if ($c.PSObject.Properties['Ds']) { $c.Ds } else { 1 }
    $c | Add-Member Dir (New-RunDir $c.Name $c.Build $c.Draw $c.Unmap $mb $ds) -Force
}

$meta = [ordered]@{
    started = (Get-Date -Format o); rounds = $Rounds; frames = $Frames; warmup = $Warmup
    jitter = $Jitter; phases = $Phases; mix = $Mix; preset = $Preset; replay = $Replay; tier2 = [bool]$Tier2; bridge = [bool]$Bridge; dred_paths = if ($Bridge) { @($configs | ForEach-Object { if ($_.Build -and $_.Dir) { [ordered]@{ name = $_.Name; dred_path = Get-DredPath $_.Dir } } }) } else { @() }; configs = @($configs | ForEach-Object { $_.Name })
    cpu = (Get-CimInstance Win32_Processor | Select-Object -First 1).Name
    gpu = (Get-CimInstance Win32_VideoController | Select-Object -First 1).Name
    driver = (Get-CimInstance Win32_VideoController | Select-Object -First 1).DriverVersion
}
$meta | ConvertTo-Json | Set-Content (Join-Path $OutDir 'meta.json') -Encoding utf8

# Two independent sweeps: capture mode and normal mode. Each owns its own rounds/configs/
# jitter loop so the two paths never share a branch. Capture ends in 'continue' at every
# exit, so the same config/round/jitter never falls through to a normal run.
if ($Capture) {
    # Present-mode capture sweep: run hookbench under PresentMon and score the present path.
    # The present path only settles when the window is composed on screen, so this needs a real
    # desktop session, not headless. hookbench is stopped in the capture finally so no run can
    # orphan it. $skipReason consolidates every skip onto ONE exit point: a 'continue' inside
    # the try/finally works (PowerShell unwinds finally first) but is fragile against future
    # edits between Push-Location and here.
    for ($r = 1; $r -le $Rounds; $r++) {
        foreach ($c in $configs) {
            $jitterSet = if ($c.Build) { $Jitter } else { @(0) }
            foreach ($j in $jitterSet) {
                $label = "$($c.Name)|r$r"
                Write-Host "round $r  $($c.Name)  jitter $j"
                Push-Location $c.Dir
                try {
                    $extra = @()
                    if ($Mix) { $extra += @('--mix', $Mix) }
                    if ($Replay) { $extra += @('--replay', $Replay) }
                    # Tier-2 flags only for configs whose build exports the test hooks; a degraded
                    # config (SkipReason set) runs tier-1 only - the flags are stripped, its name
                    # says '-tier1(no-export)', and every record carries that name.
                    $cTier2 = ($Tier2 -or $DrawHooks) -and (-not $c.SkipReason)
                    if ($cTier2) { $extra += @('--draw-hooks', '1') }
                    if ($Bridge -and $c.Build) { $extra += @('--bridge', '1') }
                    if ($cTier2 -and $SceneDraws -ge 0) { $extra += @('--scene-draws', "$SceneDraws") }
                    if ($cTier2 -and $SceneMrt) { $extra += @('--scene-mrt', '1') }
                    if ($Preset) { $extra += @('--preset', $Preset) }

                    $skipReason = $null
                    if (-not $PresentMon -or -not (Test-Path $PresentMon)) { $skipReason = "PresentMon not found: $PresentMon" }
                    if (-not $skipReason -and -not (Get-Command python -ErrorAction SilentlyContinue)) { $skipReason = 'python not found' }
                    # FG request (per-config FgPresent from SelfTest, or global -CaptureFgPresent) arms
                    # EDPE's real FG runtime via EDPE_TestFgPresent. Two graceful degradations, both loud
                    # and recorded (fg_skip in capture-status JSON), never fatal:
                    #  - build lacks the export: drop the FG request to 0, capture the baseline present path;
                    #  - export present but FFX FG DLL missing: EDPE would hang in FG init and PresentMon
                    #    would record nothing, so skip this config's capture with the reason named.
                    $fgPresent = if ($c.PSObject.Properties['FgPresent']) { $c.FgPresent } else { $CaptureFgPresent }
                    $fgSkip = ''
                    if (-not $skipReason -and $fgPresent -gt 0) {
                        if (-not (Test-BuildExport $c.Build 'EDPE_TestFgPresent')) {
                            # Probed per config: -Builds can name archives under builds\<name>, so
                            # hardcoding 'current' would probe the wrong dll. The check is cached per
                            # build, so this costs one grep per distinct build, not per round.
                            Write-Host "SKIP FG $($c.Name) r${r}: build '$($c.Build)' lacks EDPE_TestFgPresent - capturing baseline present path"
                            $fgPresent = 0
                        } else {
                            if (-not $FfxDir) { $FfxDir = Resolve-FfxDir }
                            $fgDll = Join-Path $c.Dir 'amd_fidelityfx_framegeneration_dx12.dll'
                            if (-not (Test-Path $fgDll)) {
                                $src = if ($FfxDir) { Join-Path $FfxDir 'amd_fidelityfx_framegeneration_dx12.dll' } else { '' }
                                if (-not $src -or -not (Test-Path $src)) {
                                    $fgSkip = "FG capture needs amd_fidelityfx_framegeneration_dx12.dll (no FfxDir resolved; run tools\fetch_ffx_dx11.py or pass -FfxDir)"
                                } else {
                                    try { Copy-Item $src $c.Dir -Force } catch { $fgSkip = "copy FG DLL failed: $_" }
                                }
                            }
                        }
                    }
                    if ($fgSkip) { $skipReason = $fgSkip }
                    if ($skipReason) {
                        Write-Host "SKIP $($c.Name) r${r} jitter ${j}: $skipReason"
                        # A1: a skipped capture never reaches the status check below, so $stPass
                        # would stay $true and SelfTest would exit 0 without validating anything.
                        # Mark the failure here; FG-never-armed stays a yellow warning in the
                        # SelfTest exit block at the bottom of the file.
                        # Skip is recorded in the ledger too: a skipped config must appear in
                        # captures.jsonl, not only on console - the ledger is complete or it lies.
                        # Uniform shape with the pass/fail line below: same 17 keys, same order,
                        # ts first (the sort key). Unmeasured fields carry honest empties;
                        # bridge_injected is the real pre-launch probe, never a hardcoded 0.
                        $skipObj = [ordered]@{
                            ts = (Get-Date -Format o)
                            config = $c.Name
                            round = $r
                            jitter = $j
                            status = 'skip'
                            reason = $skipReason
                            frames = 0
                            presentmon_exit = -1
                            csv = $null
                            ms_elapsed = 0
                            heartbeat_last = $null
                            bridge_requested = if ($Bridge -and $c.Build) { 1 } else { 0 }
                            bridge_injected = if ($Bridge -and $c.Build) { if (Test-DredInjected (Join-Path $c.Dir 'dxgi.dll')) { 1 } else { 0 } } else { 0 }
                            fg_requested = if ($c.PSObject.Properties['FgPresent']) { $c.FgPresent } else { $CaptureFgPresent }
                            fg_armed = 0
                            fg_skip = ''
                            bridge_note = if ($Bridge) { 'capture skipped - bridge never launched' } else { '' }
                        }
                        [IO.File]::AppendAllText((Join-Path $OutDir 'captures.jsonl'), (($skipObj | ConvertTo-Json -Compress) + "`n"), (New-Object System.Text.UTF8Encoding $false))
                        if ($SelfTest) { $stPass = $false }
                        continue
                    }
                    $capDir = Join-Path $c.Dir "capture-r$r-j$j"
                    New-Item -ItemType Directory -Force $capDir | Out-Null
                    $pmOut = Join-Path $capDir "presentmon-$($c.Name)-r$r-j$j.csv"
                    # One log per capture launch in $OutDir (same convention as the normal sweep's
                    # run-<label>.log): console AND artifact, tee'd with -Append after the bridge
                    # line. Raw CSVs and heartbeats stay in the per-config capture dirs (they are
                    # inputs to present_mode_timeline.py); the log is the human/scanner record.
                    $capLog = Join-Path $OutDir "run-$($label -replace '[|]','-')-j$j-capture.log"
                    # presentmon_run.ps1 is the one robust PresentMon path: unique session name, --timed +
                    # --terminate_after_timed so it records the window and flushes, and always tears the ETW session
                    # down on exit (the accumulation-wedge defense). It runs in-process via &; the child hookbench is
                    # stopped in the finally below so no run can orphan it. Non-admin: no --process_name (the process
                    # is '<unknown>'); the analyzer filters by name.
                    $hb = $null
                    $captureStart = Get-Date
                    # The wrapper's --timed window is the real bound on PresentMon; hookbench itself
                    # is stopped in the finally below. No separate deadline here (a second one would
                    # be unenforced theater).
                    $status = 'unknown'
                    $pmExit = -1  # -1 = the wrapper never reported an exit code (crashed); distinct from its documented 0/2/3
                    $lastHeartbeat = $null
                    $heartbeatFile = Join-Path $capDir "heartbeat-r$r-j$j.txt"
                    try {
                        # --heartbeat 120: print progress every 120 frames (~500ms at 240fps) so the agent can see
                        # hookbench is alive and detect hangs during FG init or capture.
                        # A2: capture must pass $extra (--preset, --mix). Build args as one named
                        # array so '-Flag value' pairs survive Start-Process re-tokenization. Never
                        # append '+ $extra' after a backtick continuation - '+' becomes a literal arg.
                        $capArgs = @('--frames', [int]($CaptureSeconds * 240 + 60), '--warmup', 30, '--jitter', $j,
                                        '--phases', $Phases, '--fg-cycle', $(if ($CaptureFgCycle) { $CaptureFgCycle } else { 0 }),
                                        '--fg-present', $(if ($fgPresent) { $fgPresent } else { 0 }),
                                        '--sleep-ms', $(if ($Capture) { 4 } else { 0 }),
                                        '--heartbeat', 120,
                                        '--label', "$label-capture") + $extra
                        $hb = Start-Process -FilePath (Join-Path $c.Dir 'hookbench.exe') `
                            -ArgumentList $capArgs `
                            -WorkingDirectory $c.Dir -PassThru -RedirectStandardOutput $heartbeatFile
                        Start-Sleep -Seconds 2

                        # Session name: readable prefix for diagnosis + PID for uniqueness. Per PresentMon's
                        # security model, concurrent sessions must use distinct case-insensitive names or they
                        # collide on the same trace session; a deterministic name would clash with a parallel or
                        # leftover run. The wrapper also stops this session by name on exit, so it must be unique.
                        # --bridge: name the DRED path per launch, console AND capture log (same
                        # UTF-16LE rule as the sweep: Tee writes UTF-16LE, PS 5.1 has no
                        # -Encoding). Factory coverage never silently lost (Q4).
                        if ($Bridge -and $c.Build) {
                            $dp = Get-DredPath $c.Dir
                            $msg = if ($dp -eq 'factory') { "bridge DRED path: factory (capture $label jitter $j)" } else { "bridge DRED path: system (capture $label jitter $j - no agility D3D12Core.dll staged)" }
                            Write-Host $msg
                            [IO.File]::AppendAllText($capLog, $msg + "`n", [Text.Encoding]::Unicode)
                        }
                        # Wrapper stdout must land in the log too: a failed capture is debuggable
                        # from the artifact, not only from console scrollback. Tee -Append keeps
                        # the bridge line above it (default Tee truncates).
                        & (Join-Path $PSScriptRoot 'presentmon_run.ps1') -OutFile $pmOut `
                            -SessionName "edpe-hb-$($c.Name)-r$r-j$j-$PID" -DurationSeconds $CaptureSeconds `
                            -PresentMon $PresentMon 2>&1 | Tee-Object -FilePath $capLog -Append
                        # The wrapper's exit code is the primary verdict: 0 = CSV has frames, 2 = none.
                        $pmExit = $LASTEXITCODE

                        if (Test-Path $heartbeatFile) {
                            $lines = @(Get-Content $heartbeatFile -ErrorAction SilentlyContinue | Where-Object { $_ -match '^frame \d+' })
                            if ($lines.Count -gt 0) { $lastHeartbeat = $lines[-1] }
                        }

                        # Status: the wrapper's exit code is primary (0 = CSV has frames, 2 = none, 3 = binary
                        # missing). Only when the wrapper reports no frames do we distinguish hung (hookbench never
                        # rendered, so no heartbeat) from timeout (rendered but nothing recorded). This never PASSes
                        # on stale rows when the wrapper itself reported failure.
                        if ($pmExit -eq 0) { $status = 'pass' }
                        elseif ($pmExit -eq 3) { $status = 'missing' }
                        elseif (-not $lastHeartbeat) { $status = 'hung' }
                        else { $status = 'timeout' }
                    } catch {
                        $status = "error: $_"
                        throw
                    } finally {
                        # Guarantee the capture child dies even if the capture throws: a stray hookbench locks its
                        # own exe and blocks the next run. PresentMon stops itself via --timed in the wrapper.
                        if ($hb) { try { if (-not $hb.HasExited) { Stop-Process -Id $hb.Id -Force } } catch {} }

                        # Write structured status JSON for machine-readable result. Frame count is read once here and
                        # reused for both the JSON and the summary line so they can never disagree.
                        $elapsed = ((Get-Date) - $captureStart).TotalMilliseconds
                        $frames = 0
                        if (Test-Path $pmOut) { try { $frames = @(Get-Content $pmOut -ErrorAction Stop | Select-Object -Skip 1).Count } catch {} }
                        $statusObj = [ordered]@{
                            ts = (Get-Date -Format o)   # sort key; same first field as the skip line
                            config = $c.Name
                            round = $r
                            jitter = $j
                            status = $status
                            reason = ''                  # skip-only field; empty here, uniform keys
                            frames = $frames
                            presentmon_exit = $pmExit
                            csv = if (Test-Path $pmOut) { Split-Path $pmOut -Leaf } else { $null }
                            ms_elapsed = [int]$elapsed
                            heartbeat_last = $lastHeartbeat
                            # Truth fields, all probed pre-launch so they survive the Stop-Process
                            # kill: bridge_requested (run.ps1 passed --bridge 1 - config has a staged
                            # build) / bridge_injected (marker probe verdict on the staged dxgi.dll);
                            # fg_requested/fg_armed are frame strides (--fg-present N; every Nth
                            # frame), armed < requested = degraded to baseline, fg_skip names the
                            # gap. bridge_note: under -Capture the child is killed, so the injected
                            # bridge's own DRED unregister never runs - named, never silent.
                            bridge_requested = if ($Bridge -and $c.Build) { 1 } else { 0 }
                            bridge_injected = if ($Bridge -and $c.Build) { if (Test-DredInjected (Join-Path $c.Dir 'dxgi.dll')) { 1 } else { 0 } } else { 0 }
                            fg_requested = if ($c.PSObject.Properties['FgPresent']) { $c.FgPresent } else { $CaptureFgPresent }
                            fg_armed = $fgPresent
                            # fg_skip alone must not read as 'no gap': the degrade names itself
                            # when requested-but-not-armed, empty only when armed or never asked.
                            # Fallback assumes export-missing: the sole armed-lowering path today
                            # (the Test-BuildExport probe above is the only place $fgPresent drops;
                            # any new degrade cause must set $fgSkip or widen this string's branch).
                            fg_skip = if ($fgSkip) { $fgSkip } elseif ($fgPresent -lt $(if ($c.PSObject.Properties['FgPresent']) { $c.FgPresent } else { $CaptureFgPresent })) { 'EDPE_TestFgPresent missing - baseline present path captured' } else { '' }
                            bridge_note = if ($Bridge) { 'bridge child killed by Stop-Process - injected bridge shutdown/unregister not run' } else { '' }
                        }
                        $statusObj | ConvertTo-Json | Set-Content (Join-Path $capDir "capture-status-r$r-j$j.json") -Encoding utf8
                        Write-Host "$($status.ToUpper()) $($c.Name) r${r} jitter ${j}: $frames frames, $([int]$elapsed)ms"
                        # Verdict line into the capture log: one scannable record per launch.
                        [IO.File]::AppendAllText($capLog, "$($status.ToUpper()) $($c.Name) r${r} jitter ${j}: $frames frames, $([int]$elapsed)ms`n", [Text.Encoding]::Unicode)
                        # Merged machine-readable ledger in $OutDir: every capture appends one
                        # line, ts first - sortable across runs. The per-capture json is the raw
                        # copy; this is the one place a scanner reads. Same fields, so they cannot
                        # disagree. Capture mode's ledger is captures.jsonl; sweep mode writes
                        # results.jsonl - the final print names whichever this mode produced.
                        [IO.File]::AppendAllText((Join-Path $OutDir 'captures.jsonl'), (($statusObj | ConvertTo-Json -Compress) + "`n"), (New-Object System.Text.UTF8Encoding $false))
                        # A1: record the verdict. Every capture must pass; an FG-requested config
                        # must arm FG. A build lacking EDPE_TestFgPresent degrades to baseline
                        # present - SKIP, not failure (checked at script end).
                        if ($SelfTest) {
                            if ($status -ne 'pass') { $stPass = $false }
                            if ($fgPresent -gt 0) { $stFgArmed = $true }
                        }
                    }

                    # Delay between captures: PresentMon's ETW session takes time to fully release after each run.
                    # Without this gap, consecutive captures exhaust ETW resources and wedge (error 1450).
                    Start-Sleep -Seconds 3

                    if ($status -ne 'pass') { continue }

                    if (Test-Path $pmOut) {
                        $tl = Join-Path $PSScriptRoot 'present_mode_timeline.py'
                        if (Test-Path $tl) {
                            Write-Host "present-mode capture: $($c.Name) r$r jitter $j"
                            & python -I $tl $capDir --process hookbench.exe 2>&1 | Tee-Object -FilePath $capLog -Append | Write-Host
                        } else { Write-Warning "present_mode_timeline.py not found; kept $pmOut" }
                    } else { Write-Warning "PresentMon produced no CSV for $($c.Name) r$r" }
                } finally { Pop-Location }
            }
        }
    }
} else {
    # Normal sweep: run hookbench in-process, write results.jsonl. No PresentMon, no capture dirs.
    for ($r = 1; $r -le $Rounds; $r++) {
        foreach ($c in $configs) {
            $jitterSet = if ($c.Build) { $Jitter } else { @(0) }
            foreach ($j in $jitterSet) {
                $label = "$($c.Name)|r$r"
                Write-Host "round $r  $($c.Name)  jitter $j"
                Push-Location $c.Dir
                try {
                    $extra = @()
                    if ($Mix) { $extra += @('--mix', $Mix) }
                    if ($Replay) { $extra += @('--replay', $Replay) }
                    # Tier-2 flags only for configs whose build exports the test hooks; a degraded
                    # config (SkipReason set) runs tier-1 only - the flags are stripped, its name
                    # says '-tier1(no-export)', and every record carries that name.
                    $cTier2 = ($Tier2 -or $DrawHooks) -and (-not $c.SkipReason)
                    if ($cTier2) { $extra += @('--draw-hooks', '1') }
                    if ($Bridge -and $c.Build) { $extra += @('--bridge', '1') }
                    if ($cTier2 -and $SceneDraws -ge 0) { $extra += @('--scene-draws', "$SceneDraws") }
                    if ($cTier2 -and $SceneMrt) { $extra += @('--scene-mrt', '1') }
                    if ($Preset) { $extra += @('--preset', $Preset) }

                    $runLog = Join-Path $OutDir "run-$($label -replace '[|]','-').log"
                    # --bridge: name the DRED path per launch, machine-readable in the tee'd run log.
                    # Factory coverage never silently lost (Q4). Capture mode logs the same fact into
                    # its own run-<label>-j<j>-capture.log; New-RunDir stages and prints to console.
                    if ($Bridge -and $c.Build) {
                        # Console AND run log: the operator watching stdout and the artifact reader
                        # both need the DRED path (log-only made stdout blind - pattern C's twin).
                        # One message, two destinations: drifted copies would disagree silently.
                        # Encoding: Tee writes UTF-16LE and PS 5.1 Tee-Object has no -Encoding, so
                        # the bridge line appends as UTF-16LE too - one encoding for the whole log
                        # (Add-Content's ANSI next to Tee's UTF-16LE was the mixed-encoding garbage).
                        # Tee's own BOM lands when it creates the file. The launch Tee below MUST
                        # carry -Append: its default mode truncates and erases this line.
                        $dp = Get-DredPath $c.Dir
                        $msg = if ($dp -eq 'factory') { "bridge DRED path: factory (run $label)" } else { "bridge DRED path: system (run $label - no agility D3D12Core.dll staged)" }
                        Write-Host $msg
                        [IO.File]::AppendAllText($runLog, $msg + "`n", [Text.Encoding]::Unicode)
                    }
                    # hookbench prints 'feature level 0xb000' on stderr as normal startup info. Under
                    # $ErrorActionPreference='Stop' with stderr redirected, PowerShell turns the FIRST
                    # native stderr line into a NativeCommandError and aborts the sweep at the system
                    # baseline - so merge stderr into the pipeline (it lands in the log, where real
                    # launch failures are then visible) and keep EAP on this statement at Continue.
                    $prevEap = $ErrorActionPreference
                    $ErrorActionPreference = 'Continue'
                    try {
                        & (Join-Path $c.Dir 'hookbench.exe') --frames $Frames --warmup $Warmup --jitter $j `
                            --phases $Phases --label $label --out $results @extra 2>&1 | Tee-Object -FilePath $runLog -Append
                    } finally { $ErrorActionPreference = $prevEap }
                    if ($LASTEXITCODE -ne 0) {
                        # Loud, and recorded: a failed config must not vanish from the sweep silently.
                        Write-Host "FAIL $label jitter ${j}: hookbench exit $LASTEXITCODE (see $runLog)"
                        [IO.File]::AppendAllText((Join-Path $OutDir 'failures.txt'), "$label jitter $j exit $LASTEXITCODE`n", (New-Object System.Text.UTF8Encoding $false))
                    }
                } finally { Pop-Location }
            }
        }
    }
}
# Name the artifact the mode actually produced: capture mode writes captures.jsonl
# (per-launch logs alongside), normal sweep writes results.jsonl. A print naming a
# file its mode never wrote sends people hunting for missing evidence (pattern D).
# Capture mode always writes the ledger (every launch appends, pass or fail), so its
# branch is unconditional; sweep mode can skip every config before any launch, leaving
# results.jsonl absent - name 'none' then, not a phantom path.
if ($Capture) { Write-Host "results: $(Join-Path $OutDir 'captures.jsonl')" }
elseif (Test-Path $results) { Write-Host "results: $results" }
else { Write-Host 'results: none (every config skipped)' }

# A1: SelfTest exit code. Non-zero when any capture failed. FG arming is required only when
# the build supports it (EDPE_TestFgPresent); a baseline-only validation still passes.
if ($SelfTest) {
    if (-not $stPass) { Write-Host "SELFTEST FAIL: at least one capture did not pass" -ForegroundColor Red; exit 1 }
    if (-not $stFgArmed) { Write-Host "SELFTEST: FG never armed (build lacks EDPE_TestFgPresent) - baseline present path validated only" -ForegroundColor Yellow }
    if ($Bridge) {
        # Bridge proof self-validation under -Capture (-SelfTest forces capture mode, so no
        # results.jsonl exists here): validate the capture artifacts instead. Parse every
        # status json ONCE - a parse error fails named (never swallowed: a gate that ignores
        # unreadable artifacts can pass on zero evidence). The writer names files
        # capture-status-r<r>-j<j>.json (no config token), so the system baseline is excluded
        # by its json's 'config' field, not by filename. Checks: (1) every non-system config
        # records bridge_requested=1 - run.ps1 passes --bridge 1 only to configs with a staged
        # build; (2) at least one non-system capture reports bridge_injected=1, the marker
        # probe's verdict. dredInjected=0 cannot happen at launch (exit 8), so a sweep-mode
        # record is checked against results.jsonl the same way.
        if ($Capture) {
            # Capture artifacts live under $work ($OutDir\runs\<config>\capture-r<r>-j<j>\), NOT
            # at the top level of $OutDir: searching only the stamp dir's top level finds
            # nothing and the Count -eq 0 gate fails every run. $work is the capture root.
            $stStatus = @(Get-ChildItem -Path $work -Recurse -Filter 'capture-status-*.json' -ErrorAction SilentlyContinue)
            if ($stStatus.Count -eq 0) { Write-Host "SELFTEST FAIL: -Bridge but no capture-status json under $work" -ForegroundColor Red; exit 1 }
            $parsed = @()
            foreach ($sf in $stStatus) {
                $sj = $null
                try { $sj = Get-Content $sf.FullName -Raw | ConvertFrom-Json } catch { Write-Host "SELFTEST FAIL: cannot parse $($sf.Name): $_" -ForegroundColor Red; exit 1 }
                # [bool] casts: an absent field is $null, and -not $null is $true - a stale
                # pre-bridge-schema json would pass bridge_requested vacuously. Cast makes
                # absent read as 0, matching the writer's own 0/1.
                $parsed += [pscustomobject]@{ file = $sf.Name; cfg = [string]$sj.config; req = [bool]$sj.bridge_requested; inj = [bool]$sj.bridge_injected }
            }
            foreach ($p in ($parsed | Where-Object { $_.cfg -ne 'system' })) {
                if (-not $p.req) { Write-Host "SELFTEST FAIL: -Bridge but $($p.file) (config '$($p.cfg)') has bridge_requested=0" -ForegroundColor Red; exit 1 }
            }
            if (-not ($parsed | Where-Object { $_.cfg -ne 'system' -and $_.inj })) {
                Write-Host "SELFTEST FAIL: -Bridge but no non-system capture reports bridge_injected=1 (dxgi.dll not injected?)" -ForegroundColor Red; exit 1
            }
        } else {
            $bi = @(Get-Content $results -ErrorAction SilentlyContinue | ForEach-Object { try { ($_ | ConvertFrom-Json).dredInjected } catch { $null } } | Where-Object { $_ -ne $null })
            if ($bi.Count -eq 0) { Write-Host "SELFTEST FAIL: -Bridge but no dredInjected in results.jsonl (old hookbench exe?)" -ForegroundColor Red; exit 1 }
            if (($bi | Measure-Object -Minimum).Minimum -lt 1) { Write-Host "SELFTEST FAIL: -Bridge but dredInjected=0 on some record" -ForegroundColor Red; exit 1 }
        }
    }
    Write-Host "SELFTEST PASS" -ForegroundColor Green
    exit 0
}
