# Gate smoke tests for run.ps1: the fail-named pre-launch gates must refuse to measure a
# configuration that is not actually staged, and must name the missing piece. Headless: every
# case fails before any launch, so no D3D11 adapter and no desktop session are needed.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\hookbench\test_gates.ps1 [-BuildDir <dir>]
#
# -BuildDir points at a built EDPE dxgi.dll for the export-probe and exe-dependent cases.
# Without it (and with no build-ninja/build at repo root), those cases SKIP cleanly.
#
# Checks (isolated cwd; run.ps1 auto-detects build dirs relative to its OWN folder, so cases
# 1/3/5/6 exercise the unresolved state by not passing -BuildDir):
#   1. unknown build name               -> throws naming the config and the missing dxgi.dll
#   2. -DrawHooks on a non-export build -> DEGRADES to tier-1: exit 0, config renamed
#      '-tier1(no-export)', stdout names the missing export (graceful, loud)
#   3. Elite-running guard            -> SKIP when Elite is up (a real session belongs to the user)
#   4. -BuildDir with no dxgi.dll     -> throws naming the archive name (exe must exist)
#   5. exe missing                    -> throws with the cmake build hint (build-state dependent)
#   6. unknown name + -Capture        -> still the dxgi.dll error (gate order check)
#   7. no builds at all               -> throws 'no builds to measure' or the exe hint, never a
#                                         silent system-only sweep
[CmdletBinding()]
param(
    [string]$BuildDir = ''
)
$ErrorActionPreference = 'Continue'
$here = $PSScriptRoot
$root = (Resolve-Path (Join-Path $here '..\..')).Path
$run = Join-Path $here 'run.ps1'
$tmp = Join-Path $env:TEMP 'edpe-hookbench\hb-gates'
New-Item -ItemType Directory -Force $tmp | Out-Null

if ($BuildDir -and -not [System.IO.Path]::IsPathRooted($BuildDir)) { $BuildDir = Join-Path $root $BuildDir }

# autoDetected mirrors run.ps1's default-name build-dir probe (build-ninja, build): drives the
# SKIP decision for case 7 only. -BuildDir passed explicitly counts as detected.
$autoDetected = [bool]$BuildDir
if (-not $autoDetected) {
    foreach ($cand in @('build-ninja', 'build')) {
        if ((Test-Path (Join-Path $root "$cand\dxgi.dll")) -or (Test-Path (Join-Path $root "$cand\Release\dxgi.dll"))) { $autoDetected = $true; break }
    }
}

# exe presence probe: mirrors run.ps1's search order (bin\ here, then the build dirs it would
# auto-detect: -BuildDir if given, else any build* dir at repo root holding a dxgi.dll, newest
# first). Drives the SKIP decisions below. Cases 1/3/5/6 run WITHOUT -BuildDir on purpose, to
# exercise the unresolved state; if this probe only looks under an explicit -BuildDir it will
# disagree with run.ps1 on a machine where auto-detect finds a build (case 5 then fails because
# run.ps1 resolves the exe and reaches the build precheck first).
function Find-Exe($probeRoot) {
    $c = Join-Path $probeRoot 'hookbench.exe'
    if (Test-Path $c) { return (Get-Item $c) }
    foreach ($sub in @('Release', 'RelWithDebInfo', 'Debug', 'tools\hookbench')) {
        $c2 = Join-Path (Join-Path $probeRoot $sub) 'hookbench.exe'
        if (Test-Path $c2) { return (Get-Item $c2) }
    }
    return $null
}
$exeCandidates = @()
$e0 = Find-Exe (Join-Path $here 'bin')
if ($e0) { $exeCandidates += $e0 }
if ($BuildDir -and (Test-Path $BuildDir)) {
    # explicit -BuildDir: recursive, run.ps1 searches it whole.
    $exeCandidates += @(Get-ChildItem $BuildDir -Recurse -Filter hookbench.exe -ErrorAction SilentlyContinue)
} else {
    # no -BuildDir: mirror run.ps1's auto-detect dirs (shallow + config subfolders).
    foreach ($d in (Get-ChildItem $root -Directory -Filter 'build*' -ErrorAction SilentlyContinue)) {
        if ((Test-Path (Join-Path $d.FullName 'dxgi.dll')) -or
            (@('Release','RelWithDebInfo','Debug') | Where-Object { Test-Path (Join-Path $d.FullName "$_\dxgi.dll") }).Count) {
            $e = Find-Exe $d.FullName
            if ($e) { $exeCandidates += $e }
        }
    }
}
$exeCandidates = @($exeCandidates | Sort-Object LastWriteTime -Descending)
$haveExe = $exeCandidates.Count -gt 0

$fail = 0
# run-run.ps1: capture ONLY run.ps1's own errors (file-redirected stderr, exit code), never the
# child bench's native stderr ("feature level 0xb000" goes to stdout inside run.ps1 and is
# harmless noise here). Returns @{err=...; exit=...}. -WorkingDirectory defaults to the
# isolated folder so gate cases run in the unresolved state regardless of the caller's cwd.
function Invoke-Run([hashtable]$params, [string]$WorkingDirectory = $isol) {
    $errFile = Join-Path $tmp "err-$([guid]::NewGuid().ToString('N').Substring(0,8)).txt"
    $outFile = Join-Path $tmp "out-$([guid]::NewGuid().ToString('N').Substring(0,8)).txt"
    $argv = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $run)
    # Switch vs value param. MUST type-check: '-eq $true' casts $true to Int32 (1), so
    # -Rounds 1 looks like a switch and its value gets dropped ('Missing an argument').
    # [bool] cast before -eq. $false is omitted entirely (run.ps1 has no -X:$false form).
    foreach ($k in ($params.Keys | Sort-Object)) {
        if ($params[$k] -is [bool]) {
            if ($params[$k]) { $argv += "-$k" }
        } else {
            $argv += "-$k"
            $argv += "$($params[$k])"
        }
    }
    $p = Start-Process powershell -ArgumentList $argv -WorkingDirectory $WorkingDirectory -PassThru -Wait `
        -RedirectStandardError $errFile -RedirectStandardOutput $outFile
    return @{ err = (Get-Content $errFile -Raw -ErrorAction SilentlyContinue); exit = $p.ExitCode }
}
function Expect-Throw([string]$name, [hashtable]$params, [string[]]$patterns) {
    $r = Invoke-Run $params
    if ($r.exit -eq 0) { Write-Host "FAIL ${name}: exit 0, expected non-zero"; $script:fail++; return }
    foreach ($p in $patterns) {
        if ($r.err -notlike "*$p*") { Write-Host "FAIL ${name}: stderr does not name '$p' (exit $($r.exit)): $($r.err.Trim())"; $script:fail++; return }
    }
    Write-Host "OK   ${name}"
}

$isol = Join-Path $tmp 'isolate'
New-Item -ItemType Directory -Force $isol | Out-Null

Push-Location $isol
try {
    # 1: unknown build name fails named before any launch.
    Expect-Throw 'unknown-build' @{ Builds = 'no-such-build'; Rounds = 1; Frames = 10; Warmup = 1; OutDir = (Join-Path $tmp 'g1') } @('no-such-build', 'dxgi.dll')

    # 3: Elite guard must not misfire while Elite is closed; the build gate still names the config.
    if (Get-Process EliteDangerous64 -ErrorAction SilentlyContinue) {
        Write-Host 'SKIP elite-guard: Elite is running (not ours to close)'
    } else {
        Expect-Throw 'elite-guard-process-name' @{ Builds = 'no-such-build'; Rounds = 1; Frames = 10; Warmup = 1; OutDir = (Join-Path $tmp 'g3') } @('no-such-build')
    }

    # 4: an explicit -BuildDir without any dxgi.dll names the archive name. Needs a resolvable
    # exe (run.ps1's exe gate fires first, by design).
    $empty = Join-Path $tmp 'no-dll-here'
    New-Item -ItemType Directory -Force $empty | Out-Null
    if ($haveExe) {
        Expect-Throw 'builddir-no-dll' @{ BuildDir = $empty; Builds = 'somearchivename'; Rounds = 1; Frames = 10; Warmup = 1; OutDir = (Join-Path $tmp 'g4') } @('somearchivename', 'dxgi.dll')
    } else {
        Write-Host 'SKIP builddir-no-dll: hookbench.exe not built (exe gate fires first)'
    }

    # 5: exe missing -> the cmake build hint. Only assertable when nothing resolves an exe.
    if (-not $haveExe) {
        Expect-Throw 'exe-missing-hint' @{ Builds = 'no-such-build'; Rounds = 1; Frames = 10; Warmup = 1; OutDir = (Join-Path $tmp 'g5') } @('cmake', 'hookbench')
    } else {
        Write-Host 'SKIP exe-missing-hint: hookbench.exe is built'
    }

    # 6: gate order - with -Capture set, a missing build still fails as dxgi.dll (or the exe
    # hint when the exe is absent), never as PresentMon-missing and never silently.
    Expect-Throw 'capture-gate-order' @{ Builds = 'no-such-build'; Rounds = 1; Frames = 10; Warmup = 1; Capture = $true; OutDir = (Join-Path $tmp 'g6') } @('no-such-build', 'dxgi.dll')

    # 7: no builds at all must fail named, never a silent system-only sweep. Assertable when
    # auto-detect finds no build dir (a repo with no built EDPE); when a build dir exists, the
    # default sweep is legitimate - assert it includes an EDPE config, not system-only.
    if (-not $autoDetected) {
        # Two separate assertions: exe-missing fires first (no build* dir), then no-builds.
        # Expect-Throw checks one pattern set per call, so split them. The no-builds case must
        # omit Builds: any name gives $Builds.Count 1, so run.ps1 dies on the missing-dxgi.dll
        # precheck (L397) before the no-builds throw (L221). Empty Builds with nothing
        # auto-detected is the only shape that reaches it.
        Expect-Throw 'exe-missing-hint' @{ Rounds = 1; Frames = 10; Warmup = 1; OutDir = (Join-Path $tmp 'g7exe') } @('cmake', 'hookbench')
        if (-not $haveExe) {
            Write-Host 'SKIP no-builds: hookbench.exe not built (exe gate fires first)'
        } else {
            Expect-Throw 'no-builds' @{ Rounds = 1; Frames = 10; Warmup = 1; OutDir = (Join-Path $tmp 'g7') } @('no builds to measure')
        }
    } else {
        $r = Invoke-Run @{ Rounds = 1; Frames = 10; Warmup = 1; OutDir = (Join-Path $tmp 'g7alt') }
        if ($r.exit -ne 0) { Write-Host "FAIL default-sweep: exit $($r.exit): $($r.err.Trim())"; $fail++ }
        else {
            $labels = @(Get-Content (Join-Path $tmp 'g7alt\results.jsonl') | ForEach-Object { ($_ | ConvertFrom-Json).label.Split('|')[0] } | Sort-Object -Unique)
            # Allow 'current' and any fast-path split variants (current-fp-on, current-fp-off):
            # the assertion is 'not system-only', not exact label match.
            $edpeLabels = @($labels | Where-Object { $_ -like 'current*' })
            if ($edpeLabels.Count -eq 0) { Write-Host "FAIL default-sweep: system-only (labels: $($labels -join ','))"; $fail++ }
            else { Write-Host 'OK   default-sweep-not-system-only' }
        }
    }
} finally { Pop-Location }

# 2: -DrawHooks against a build without the export DEGRADES to tier-1 (graceful, loud):
# exit 0, config renamed '-tier1(no-export)', stdout names the missing export. Only assertable
# when a real build dir exists and its dxgi.dll lacks the export; otherwise SKIP.
$dll = if ($BuildDir) { Join-Path $BuildDir 'dxgi.dll' } else { '' }
if ($dll -and (Test-Path $dll) -and -not (Select-String -Path $dll -Pattern 'EDPE_BeginDrawHooksForTest' -SimpleMatch -Quiet -ErrorAction SilentlyContinue)) {
    Push-Location $isol
    try {
        $outd = Join-Path $tmp 'g2'
        $r = Invoke-Run @{ BuildDir = $BuildDir; Builds = 'current'; DrawHooks = $true; Rounds = 1; Frames = 10; Warmup = 1; OutDir = $outd }
        if ($r.exit -ne 0) { Write-Host "FAIL drawhooks-degrades: exit $($r.exit): $($r.err.Trim())"; $fail++ }
        else {
            $labels = @(Get-Content (Join-Path $outd 'results.jsonl') | ForEach-Object { ($_ | ConvertFrom-Json).label.Split('|')[0] } | Sort-Object -Unique)
            # Allow any label containing 'tier1(no-export)': the assertion is that degradation happened,
            # not exact label match (fast-path splits add -fp-on/-fp-off suffixes).
            $degradedLabels = @($labels | Where-Object { $_ -like '*tier1(no-export)*' })
            if ($degradedLabels.Count -eq 0) { Write-Host "FAIL drawhooks-degrades: no degraded label (labels: $($labels -join ','))"; $fail++ }
            else { Write-Host 'OK   drawhooks-degrades-to-tier1' }
        }
    } finally { Pop-Location }
} else {
    Write-Host 'SKIP drawhooks-degrades: no non-export build dxgi.dll available'
}

if ($fail -eq 0) { Write-Host 'GATE SMOKE PASS' } else { Write-Host "GATE SMOKE FAIL ($fail)" }
exit $fail
