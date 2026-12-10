# Smoke tests for the PresentMon capture path: presentmon_run.ps1 and present_mode_timeline.py.
#
# These need a real desktop session with PresentMon available, so they SKIP cleanly (exit 0) when
# PresentMon or python cannot run headless. They are wired into test.ps1 and must never fail a
# headless CI run — they only assert when the capture stack is actually usable.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\hookbench\test_capture.ps1
#
# Checks:
#   1. presentmon_run.ps1 with a bad -PresentMon path exits non-zero and leaves no session behind.
#   2. presentmon_run.ps1 on a live hookbench capture exits 0 and writes a CSV with rows.
#   3. present_mode_timeline.py parses that capture dir without crashing and prints an end state.
#   4. After all captures, no edpe-* ETW session is left running (the accumulation-wedge guard).
[CmdletBinding()]
param(
    # Empty = discover (PATH, AMD Adrenalin, winget/Intel candidates); explicit param overrides.
    [string]$PresentMon = '',
    [int]$CaptureSeconds = 3,
    # Scene preset passed to hookbench. Default 'day' mirrors run.ps1's -Preset default: a
    # preset-less run reproduces the AMD driver crash noted in the README, so the capture
    # smoke must never launch without one. Empty is normalized to 'day': hookbench's
    # applyPreset("") fails at startup and the child would die inside the capture window,
    # making the smoke misreport as "no rows" instead of naming the bad parameter.
    [string]$Preset = 'day'
)
if (-not $Preset) { $Preset = 'day' }
$ErrorActionPreference = 'Continue'
$here = $PSScriptRoot
$wrapper = Join-Path $here 'presentmon_run.ps1'
$analyzer = Join-Path $here 'present_mode_timeline.py'
$hookbench = ''
foreach ($sub in @('', 'Release', 'RelWithDebInfo', 'Debug')) {
    $c = if ($sub) { Join-Path (Join-Path $here "bin\$sub") 'hookbench.exe' } else { Join-Path $here 'bin\hookbench.exe' }
    if (Test-Path $c) { $hookbench = $c; break }
}
if (-not $hookbench) {
    # Same newest-first search as run.ps1: bin\ here, then every build* dir at repo root.
    $rootDir = Resolve-Path (Join-Path $here '..\..')
    $cands = @()
    foreach ($d in (Get-ChildItem $rootDir -Directory -Filter 'build*' -ErrorAction SilentlyContinue)) {
        $cands += @(Get-ChildItem $d.FullName -Recurse -Filter hookbench.exe -ErrorAction SilentlyContinue)
    }
    $cands = @($cands | Sort-Object LastWriteTime -Descending)
    if ($cands.Count) { $hookbench = $cands[0].FullName }
}
$tmp = Join-Path $env:TEMP 'edpe-hookbench'
New-Item -ItemType Directory -Force $tmp | Out-Null

function LeakedSessions { (logman query -ets 2>&1) | Select-String 'edpe-' }

$fail = 0

# --- skip cleanly when the capture stack is unavailable ---
if (-not $PresentMon) {
    # Same discovery chain as run.ps1 Resolve-PresentMon: PATH command, AMD bundle, winget/Intel candidates.
    $cmd = Get-Command presentmon -ErrorAction SilentlyContinue | Where-Object { $_.SourceType -eq 'Path' } | Select-Object -First 1
    if ($cmd -and (Test-Path $cmd.Source -PathType Leaf)) { $PresentMon = $cmd.Source }
    foreach ($p in @(
        'C:\Program Files\AMD\CNext\CNext\PresentMon-x64.exe',
        "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\Intel.PresentMon_Microsoft.Winget.Source_8wekyb3d8bbwe\PresentMon-x64.exe",
        'C:\Program Files\Intel\Presentation Service\PresentMon-x64.exe',
        'C:\Program Files\Intel\PresentMon\PresentMon-x64.exe')) {
        if ($PresentMon) { break }
        if (Test-Path $p -PathType Leaf) { $PresentMon = $p }
    }
    if (-not $PresentMon) {
        foreach ($d in (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Filter 'Intel.PresentMon*' -Directory -ErrorAction SilentlyContinue)) {
            $found = Get-ChildItem $d.FullName -Recurse -Filter 'PresentMon-x64.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($found) { $PresentMon = $found.FullName; break }
        }
    }
}
if (-not $PresentMon) { Write-Host 'SKIP capture smoke: PresentMon not found (no PATH copy, no AMD/winget/Intel candidate)'; exit 0 }
if (-not (Test-Path $hookbench)) { Write-Host "SKIP capture smoke: hookbench.exe not built"; exit 0 }
if (-not (Get-Command python -ErrorAction SilentlyContinue)) { Write-Host "SKIP capture smoke: python not found"; exit 0 }

Write-Host "== wrapper: bad PresentMon path is a clean failure =="
$bad = Join-Path $tmp 'no-such-presentmon.exe'
& $wrapper -OutFile (Join-Path $tmp 'cap-bad.csv') -PresentMon $bad -DurationSeconds 1 2>&1 | Out-Host
if ($LASTEXITCODE -eq 0) { Write-Host "FAIL: bad PresentMon path returned 0"; $fail = 1 }
else { Write-Host "OK: bad path exited $LASTEXITCODE" }

Write-Host "== wrapper + analyzer: live capture =="
$hb = $null
try {
    $hb = Start-Process -FilePath $hookbench `
        -ArgumentList @('--frames', [int]($CaptureSeconds * 240 + 60), '--warmup', 30, '--phases', 'mixed',
                        '--sleep-ms', 4, '--heartbeat', 120, '--preset', $Preset) -PassThru
    Start-Sleep -Seconds 2
    $csv = Join-Path $tmp "cap-smoke-$PID.csv"
    if (Test-Path $csv) { Remove-Item $csv -Force }
    & $wrapper -OutFile $csv -SessionName "edpe-smoke-$PID" -DurationSeconds $CaptureSeconds -PresentMon $PresentMon 2>&1 | Out-Host
    $pmExit = $LASTEXITCODE
    if ($pmExit -ne 0) { Write-Host "FAIL: wrapper exit $pmExit"; $fail = 1 }
    $rows = 0
    if (Test-Path $csv) { try { $rows = @(Get-Content $csv -ErrorAction Stop | Select-Object -Skip 1).Count } catch {} }
    if ($rows -le 0) { Write-Host "FAIL: capture wrote no rows"; $fail = 1 }
    else { Write-Host "OK: capture wrote $rows rows" }

    Write-Host "== analyzer: parses the capture CSV =="
    python -I $analyzer $csv --process hookbench.exe 2>&1 | Out-Host
    if ($LASTEXITCODE -ne 0) { Write-Host "FAIL: analyzer exit $LASTEXITCODE"; $fail = 1 }
} finally {
    if ($hb) { try { if (-not $hb.HasExited) { Stop-Process -Id $hb.Id -Force } } catch {} }
}

Write-Host "== wedge guard: no leaked edpe sessions =="
$leaked = LeakedSessions
if ($leaked) { Write-Host "FAIL: leaked sessions still running:"; $leaked | Out-Host; $fail = 1 }
else { Write-Host "OK: no leaked edpe sessions" }

if ($fail -eq 0) { Write-Host "CAPTURE SMOKE PASS" } else { Write-Host "CAPTURE SMOKE FAIL" }
exit $fail
