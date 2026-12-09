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
    # (needs a build whose dxgi.dll exports EDPE_BeginDrawHooksForTest; the export probe fails named
    # when it is absent). The FidelityFX and D3D12 DLLs are copied from -FfxDir.
    [switch]$Tier2,
    # ini [Upscaler] Backend value: 0=None (bypass), 1=NvidiaDlss, 2=AmdFsr (FSR 3.1),
    # 3=Taa (Modded TAA, reactive ON, no FFX DLLs), 4=BasicTaa. Overrides -Tier2's implicit 4.
    [int]$Backend = -1,
    # Force hookbench --draw-hooks 1 even without -Tier2 (reactive-on runs at Backend=2/3 need
    # the draw hooks so EDPE observes scene color/depth and reconstruction runs).
    [switch]$DrawHooks,
    # hookbench --scene-draws F: share of render-target blocks bound with the scene depth buffer.
    # Default 1.0 in hookbench; pass <1 to exercise the non-scene-RT path.
    [double]$SceneDraws = -1,
    # hookbench --scene-mrt 1: emulate Cobra's main-scene pass (4-MRT G-buffer + R32G8X24_TYPELESS
    # depth, then backbuffer RTV0 with no DSV) so EDPE observes scene color/depth and reconstruction
    # runs game-free. Needs -DrawHooks (EDPE_BeginDrawHooksForTest) and a reactive-on -Backend (2/3).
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
    # game-free. Needs a build whose dxgi.dll exports EDPE_TestFgPresent; the export probe fails named otherwise.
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
# -BuildDir and every other build* dir at repo root (a stale bin\ copy must not beat a fresh
# CMake output; the search must mirror auto-detect, else an unspecified -BuildDir whose exe
# lives in a build* dir would throw the exe hint before reaching the build precheck).
$BuildDir = [string]$BuildDir  # stays '' when neither given nor auto-detected
$exeDirs = @((Join-Path $PSScriptRoot 'bin'), $BuildDir)
foreach ($d in (Find-BuildDir @('build-ninja', 'build'))) { $exeDirs += $d.FullName }
foreach ($d in (Get-ChildItem $root -Directory -Filter 'build*' -ErrorAction SilentlyContinue)) {
    if ($exeDirs -notcontains $d.FullName) { $exeDirs += $d.FullName }
}
$exeCandidates = @()
foreach ($d in $exeDirs) {
    if (-not $d) { continue }
    foreach ($sub in @('', 'Release', 'RelWithDebInfo', 'Debug')) {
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
$work = Join-Path $PSScriptRoot 'out\runs'
# FFX is only consumed when tier-2/FG is active (New-RunDir's copy condition and the FG
# preflight). Discovering it on a tier-1 run would cost time and, when absent, throw before
# any launch - a tier-1 sweep must work without FidelityFX on the machine.
$needFfx = $Tier2 -or ($Backend -gt 0) -or $SceneMrt -or ($CaptureFgPresent -gt 0)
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
    if (-not $FfxDir) { throw "tier-2/FG run needs FidelityFX DLLs (checked external\FidelityFX, EDPE_TEST_DIR\builds); run tools\fetch_ffx_dx11.py or pass -FfxDir." }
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
            Copy-Item (Join-Path $FfxDir 'D3D12') $dir -Recurse -Force
        }
        # NOTE: plain DrawHook= has no reader in any EDPE ref (audited 2026-12) and $dh was
        # never interpolated into the ini below - dead fallback, removed. -DrawHooks/-Tier2 on
        # a build without EDPE_BeginDrawHooksForTest now fails pre-launch (export probe).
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
        Set-Content -Path (Join-Path $dir 'edpe.ini') -Value $ini -Encoding ascii
    } else {
        Get-ChildItem $dir -Filter *.dll | Remove-Item -Force
    }
    return $dir
}

# Configuration list: name, build, switches.
if (-not $SwitchBuilds) {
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

# Export probe: -DrawHooks/-Tier2 need EDPE_BeginDrawHooksForTest in the build's dxgi.dll.
# Plain DrawHook= has no reader in any EDPE ref (binary-grep audit over the whole tree,
# 2026-12), so a non-export build cannot force hooks via ini: fail-named before launch
# instead of exiting 7 mid-run. The grep was cross-checked against dumpbin export tables over
# every archived dxgi.dll: no ordinal-only misses, no false positives. -SimpleMatch: a regex
# '.' would match any byte and could pass a corrupted name, silently measuring unhooked.
if ($DrawHooks -or $Tier2) {
    foreach ($c in $configs) {
        if (-not $c.Build) { continue }
        $src = Resolve-BuildDll $c.Build
        if (-not $src) { continue }  # precheck above already threw for checked classes
        $dll = Join-Path $src 'dxgi.dll'
        if (-not (Select-String -Path $dll -Pattern 'EDPE_BeginDrawHooksForTest' -SimpleMatch -Quiet -ErrorAction SilentlyContinue)) {
            throw "config '$($c.Name)': build '$($c.Build)' lacks EDPE_BeginDrawHooksForTest; -DrawHooks/-Tier2 unsupported on it (needs a build with the test-hook exports)"
        }
    }
}

foreach ($c in $configs) {
    $mb = if ($c.PSObject.Properties['Mb']) { $c.Mb } else { 'auto' }
    $ds = if ($c.PSObject.Properties['Ds']) { $c.Ds } else { 1 }
    $c | Add-Member Dir (New-RunDir $c.Name $c.Build $c.Draw $c.Unmap $mb $ds) -Force
}

$meta = [ordered]@{
    started = (Get-Date -Format o); rounds = $Rounds; frames = $Frames; warmup = $Warmup
    jitter = $Jitter; phases = $Phases; mix = $Mix; preset = $Preset; replay = $Replay; tier2 = [bool]$Tier2; configs = @($configs | ForEach-Object { $_.Name })
    cpu = (Get-CimInstance Win32_Processor | Select-Object -First 1).Name
    gpu = (Get-CimInstance Win32_VideoController | Select-Object -First 1).Name
    driver = (Get-CimInstance Win32_VideoController | Select-Object -First 1).DriverVersion
}
$meta | ConvertTo-Json | Set-Content (Join-Path $OutDir 'meta.json') -Encoding utf8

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
                if ($Tier2 -or $DrawHooks) { $extra += @('--draw-hooks', '1') }
                if ($SceneDraws -ge 0) { $extra += @('--scene-draws', "$SceneDraws") }
                if ($SceneMrt) { $extra += @('--scene-mrt', '1') }
                if ($Preset) { $extra += @('--preset', $Preset) }

                if ($Capture) {
                    # Present-mode capture: run hookbench under PresentMon and score the present path.
                    # The present path only settles when the window is composed on screen, so this needs
                    # a real desktop session, not headless. hookbench is stopped in the capture finally so
                    # no run can orphan it. $skipReason consolidates every skip onto ONE exit point: a
                    # 'continue' inside the try/finally works (PowerShell unwinds finally first) but is
                    # fragile against future edits between Push-Location and here.
                    $skipReason = $null
                    if (-not (Test-Path $PresentMon)) { $skipReason = "PresentMon not found: $PresentMon" }
                    if (-not $skipReason -and -not (Get-Command python -ErrorAction SilentlyContinue)) { $skipReason = 'python not found' }
                    # Preflight: -CaptureFgPresent (or per-config FgPresent in SelfTest) arms EDPE's real FG
                    # runtime, which loads the FidelityFX FG backend DLL on the next Present. If that DLL is missing,
                    # EDPE hangs during FG init and no frames ever present: PresentMon records nothing. Copy it here
                    # so every capture with FG works without -Tier2. Harmless when the build does not export
                    # EDPE_TestFgPresent. If it cannot be copied, mark this config failed and continue: one bad
                    # config must not abort the whole sweep.
                    $fgPresent = if ($c.PSObject.Properties['FgPresent']) { $c.FgPresent } else { $CaptureFgPresent }
                    if (-not $skipReason -and $fgPresent -gt 0) {
                        if (-not $FfxDir) { $FfxDir = Resolve-FfxDir }
                        $fgDll = Join-Path $c.Dir 'amd_fidelityfx_framegeneration_dx12.dll'
                        if (-not (Test-Path $fgDll)) {
                            $src = if ($FfxDir) { Join-Path $FfxDir 'amd_fidelityfx_framegeneration_dx12.dll' } else { '' }
                            if (-not $src -or -not (Test-Path $src)) {
                                $skipReason = "FG capture needs amd_fidelityfx_framegeneration_dx12.dll (no FfxDir resolved; run tools\fetch_ffx_dx11.py or pass -FfxDir)"
                            } else {
                                try { Copy-Item $src $c.Dir -Force } catch { $skipReason = "copy FG DLL failed: $_" }
                            }
                        }
                    }
                    if ($skipReason) { Write-Host "SKIP $($c.Name) r${r} jitter ${j}: $skipReason"; continue }
                    $capDir = Join-Path $c.Dir "capture-r$r-j$j"
                    New-Item -ItemType Directory -Force $capDir | Out-Null
                    $pmOut = Join-Path $capDir "presentmon-$($c.Name)-r$r-j$j.csv"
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
                        $hb = Start-Process -FilePath (Join-Path $c.Dir 'hookbench.exe') `
                            -ArgumentList @('--frames', [int]($CaptureSeconds * 240 + 60), '--warmup', 30, '--jitter', $j,
                                            '--phases', $Phases, '--fg-cycle', $(if ($CaptureFgCycle) { $CaptureFgCycle } else { 0 }),
                                            '--fg-present', $(if ($fgPresent) { $fgPresent } else { 0 }),
                                            '--sleep-ms', $(if ($Capture) { 4 } else { 0 }),
                                            '--heartbeat', 120,
                                            '--label', "$label-capture") `
                            -WorkingDirectory $c.Dir -PassThru -RedirectStandardOutput $heartbeatFile
                        Start-Sleep -Seconds 2

                        # Session name: readable prefix for diagnosis + PID for uniqueness. Per PresentMon's
                        # security model, concurrent sessions must use distinct case-insensitive names or they
                        # collide on the same trace session; a deterministic name would clash with a parallel or
                        # leftover run. The wrapper also stops this session by name on exit, so it must be unique.
                        & (Join-Path $PSScriptRoot 'presentmon_run.ps1') -OutFile $pmOut `
                            -SessionName "edpe-hb-$($c.Name)-r$r-j$j-$PID" -DurationSeconds $CaptureSeconds `
                            -PresentMon $PresentMon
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
                            config = $c.Name
                            round = $r
                            jitter = $j
                            status = $status
                            frames = $frames
                            presentmon_exit = $pmExit
                            csv = if (Test-Path $pmOut) { Split-Path $pmOut -Leaf } else { $null }
                            ms_elapsed = [int]$elapsed
                            heartbeat_last = $lastHeartbeat
                        }
                        $statusObj | ConvertTo-Json | Set-Content (Join-Path $capDir "capture-status-r$r-j$j.json") -Encoding utf8
                        Write-Host "$($status.ToUpper()) $($c.Name) r${r} jitter ${j}: $frames frames, $([int]$elapsed)ms"
                    }
                    
                    # Delay between captures: PresentMon's ETW session takes time to fully release after each run.
                    # Without this gap, consecutive captures exhaust ETW resources and wedge (error 1450).
                    Start-Sleep -Seconds 3
                    
                    if ($status -ne 'pass') { continue }
                    
                    if (Test-Path $pmOut) {
                        $tl = Join-Path $PSScriptRoot 'present_mode_timeline.py'
                        if (Test-Path $tl) {
                            Write-Host "present-mode capture: $($c.Name) r$r jitter $j"
                            & python -I $tl $capDir --process hookbench.exe 2>&1 | Write-Host
                        } else { Write-Warning "present_mode_timeline.py not found; kept $pmOut" }
                    } else { Write-Warning "PresentMon produced no CSV for $($c.Name) r$r" }
                    continue
                }

                $runLog = Join-Path $OutDir "run-$($label -replace '[|]','-').log"
                # hookbench prints 'feature level 0xb000' on stderr as normal startup info. Under
                # $ErrorActionPreference='Stop' with stderr redirected, PowerShell turns the FIRST
                # native stderr line into a NativeCommandError and aborts the sweep at the system
                # baseline - so merge stderr into the pipeline (it lands in the log, where real
                # launch failures are then visible) and keep EAP on this statement at Continue.
                $prevEap = $ErrorActionPreference
                $ErrorActionPreference = 'Continue'
                try {
                    & (Join-Path $c.Dir 'hookbench.exe') --frames $Frames --warmup $Warmup --jitter $j `
                        --phases $Phases --label $label --out $results @extra 2>&1 | Tee-Object -FilePath $runLog
                } finally { $ErrorActionPreference = $prevEap }
                if ($LASTEXITCODE -ne 0) {
                    # Loud, and recorded: a failed config must not vanish from the sweep silently.
                    Write-Host "FAIL $label jitter ${j}: hookbench exit $LASTEXITCODE (see $runLog)"
                    Add-Content -Path (Join-Path $OutDir 'failures.txt') -Value "$label jitter $j exit $LASTEXITCODE"
                }
            } finally { Pop-Location }
        }
    }
}
Write-Host "results: $results"
