# One robust PresentMon capture, built so it can never wedge the machine.
# HARD RULE: every capture must give the player time to switch back to the game before recording starts.
# Either run it behind an explicit Start-Sleep in the same one-liner (shown below), or let a wrapper
# handle the delay. Never launch a recording that starts against whatever window happens to be focused.
# -OutFile: the folder must already exist (Resolve-Path fails otherwise) and any existing file is overwritten,
# so a retry with the same name works from any shell. run.ps1 creates its folders itself.
# Usage (ONE LINE each, paths relative to the repository root):
#   direct, non-elevated, delay inline (works in any shell; create the out dir first):
#               powershell -NoProfile -ExecutionPolicy Bypass -Command "New-Item -ItemType Directory -Force tools\hookbench\out | Out-Null; Start-Sleep 20; & 'tools\hookbench\presentmon_run.ps1' -OutFile 'tools\hookbench\out\<name>.csv' -DurationSeconds 60"
#   elevated (name filter works there):
#               powershell -NoProfile -ExecutionPolicy Bypass -File tools\hookbench\presentmon_run.ps1 -OutFile out\<name>.csv -DurationSeconds 60 -ProcessName EliteDangerous64.exe
# Why this exists: PresentMon leaks its ETW trace session unless it is torn down explicitly, and Intel treats
# that as out of scope (SECURITY.md: "stale named objects ... that prevents PresentMon from creating or servicing
# later sessions" is not a bug they will fix). A leaked session makes every later capture write no CSV until
# reboot. This wrapper prevents that:
#   1. Unique session name per run, so runs never collide on the default "PresentMon" session.
#   2. --timed N --terminate_after_timed: record the window, then PresentMon exits and flushes on its own.
#   3. Cleanup always tears the session down with --terminate_existing_session (the flag that actually frees it;
#      --stop_existing_session only applies before starting a new session and would leak it here), plus a kill
#      backstop in the finally block for Ctrl+C / error paths.
# Exit codes: 0 = CSV has frames; 2 = capture ran but wrote no rows (possibly wedged); 3 = PresentMon missing.
# Requires: PresentMon from AMD Adrenalin, or pass -PresentMon <path>.
param(
    [Parameter(Mandatory = $true)][string]$OutFile,
    # PresentMon's default session name is "PresentMon". A unique name per run stops runs colliding on it.
    [string]$SessionName = '',
    [int]$DurationSeconds = 60,
    # Pass a process name only in an elevated session. Non-admin PresentMon cannot target by name (the
    # process appears as '<unknown>'); it then records the whole session and the analyzer filters.
    [string]$ProcessName = '',
    # Drop frames that were never displayed (DisplayedTime == NA). Off by default: unshown frames are a
    # present-path health symptom (the judder signature), so we keep them unless the caller opts out.
    [switch]$ExcludeDropped,
    [string]$PresentMon = 'C:\Program Files\AMD\CNext\CNext\PresentMon-x64.exe',
    # Extra raw PresentMon arguments, e.g. @{ '--date_time' = $true } or '--no_console_stats'.
    [hashtable]$ExtraArgs = @{}
)
$ErrorActionPreference = 'Continue'  # PresentMon writes benign warnings to stderr; never abort on them
# A missing binary is a clean configuration error, not a crash: exit with a distinct code and a one-line message
# so callers (run.ps1, tests) branch on it without a PowerShell stack trace. 3 = PresentMon binary missing.
if (-not (Test-Path $PresentMon)) { Write-Warning "PresentMon not found: $PresentMon"; exit 3 }
if (-not $SessionName) { $SessionName = "edpe-$PID-$(Get-Random)" }
$OutFile = (Resolve-Path (Split-Path $OutFile -Parent) | Join-Path -ChildPath (Split-Path $OutFile -Leaf))
if (Test-Path $OutFile) { Remove-Item $OutFile -Force }

$pm = $null
# Script scope: Stop-PresentMon and the lingering-process backstop below both filter by this leaf
# name. Declaring it inside the function would leave line 97's filter empty (Name='').
$pmLeaf = Split-Path $PresentMon -Leaf
function Test-SessionAlive([string]$name) {
    # Ground truth for "did the session leak": enumerate running ETW sessions and look for this name. This is
    # the same check test_capture.ps1 uses to prove no leak. (logman query <name> -ets is unreliable here: it
    # reports "Data Collector Set was not found" even for sessions PresentMon created, so we list instead.)
    # --terminate_existing_session returns non-zero both on failure and when there is nothing to tear down (the
    # clean case), so its exit code cannot be the gate - this enumeration can.
    $q = (logman query -ets 2>&1) | Out-String
    return ($q -match [regex]::Escape($name))
}
function Stop-PresentMon {
    # Last-resort cleanup in finally: kill OUR live PresentMon and terminate the named session so no ETW trace
    # is orphaned on an error, Ctrl+C, or kill. --terminate_existing_session is the flag that frees a lingering
    # session (--stop_existing_session only applies at startup and would leak it here). Kill by OUR session name
    # on the command line, never by image name: a parallel user's capture must survive our teardown.
    if ($pm) { try { if (-not $pm.HasExited) { Stop-Process -Id $pm.Id -Force } } catch {} }
    # Filter by the actual binary's leaf name, not a hardcoded 'PresentMon-x64.exe': -PresentMon
    # can point at a renamed or ARM64 build, and the hardcoded name would miss those processes.
    # $pmLeaf is script scope (set next to $pm) so the backstop in the try block sees it too.
    Get-CimInstance Win32_Process -Filter "Name='$pmLeaf'" -ErrorAction SilentlyContinue |
        Where-Object { $_.CommandLine -like "*$SessionName*" } | ForEach-Object {
            try { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue } catch {}
        }
    & $PresentMon --terminate_existing_session --session_name $SessionName 2>&1 | Out-Null
    if (Test-SessionAlive $SessionName) { Write-Warning "finally: session $SessionName still alive after teardown; a leaked session may wedge later captures." }
}
# Trap covers Ctrl+C and pipeline termination; finally covers normal and error paths. Either is enough to
# release the ETW session, but both are belt-and-braces against a wedged machine.
try {
    $trapBlock = { Stop-PresentMon }
    trap { & $trapBlock; break }

    # --qpc_time_ms: emit CPUStartQPCTime so present_mode_timeline.py can place flip<->copy transitions on a
    # real timeline. Without it the analyzer falls back to index-based seconds and cannot align phases.
    $args = @('--output_file', $OutFile, '--session_name', $SessionName, '--qpc_time_ms')
    if ($ProcessName) { $args += @('--process_name', $ProcessName) }
    if ($ExcludeDropped) { $args += '--exclude_dropped' }
    foreach ($k in $ExtraArgs.Keys) { $v = $ExtraArgs[$k]; if ($v -is [string]) { $args += @($k, $v) } else { $args += $k } }
    # --timed records for the window; --terminate_after_timed makes PresentMon terminate when the timed capture
    # completes (per the official console-app README), flushing the CSV and releasing itself. The kill-by-name
    # below is a backstop in case it ever lingers past the grace window.
    $args += @('--timed', $DurationSeconds, '--terminate_after_timed')

    Write-Host "PresentMon: session=$SessionName duration=${DurationSeconds}s out=$OutFile"
    $pm = Start-Process -FilePath $PresentMon -ArgumentList $args -PassThru
    # Wait for the timed window plus a flush grace. --terminate_after_timed exits PresentMon on its own; if it
    # ever lingers, kill by OUR session name so the session can be torn down below. Never kill by image name:
    # that would nuke a parallel user's capture (the same rule as run.ps1's stray cleanup).
    $deadline = (Get-Date).AddSeconds($DurationSeconds + 5)
    while ((Get-Date) -lt $deadline -and -not $pm.HasExited) { Start-Sleep -Milliseconds 200 }
    if (-not $pm.HasExited) {
        Get-CimInstance Win32_Process -Filter "Name='$pmLeaf'" -ErrorAction SilentlyContinue |
            Where-Object { $_.CommandLine -like "*$SessionName*" } | ForEach-Object {
                try { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue } catch {}
            }
        $killDeadline = (Get-Date).AddSeconds(5)
        while ((Get-Date) -lt $killDeadline -and -not $pm.HasExited) { Start-Sleep -Milliseconds 100 }
    }

    # Tear down the trace session with --terminate_existing_session. This is the flag that actually releases a
    # lingering session: --stop_existing_session only stops a session *before starting a new one* and is a no-op
    # for cleanup, so using it here leaked the session (the accumulation wedge). Confirmed against SECURITY.md:
    # PresentMon will not fix stale-session exhaustion, so this explicit teardown is the only defense.
    & $PresentMon --terminate_existing_session --session_name $SessionName 2>&1 | Out-Null
    if (Test-SessionAlive $SessionName) { Write-Warning "Session $SessionName still alive after teardown; a leaked session may wedge later captures." }
    Start-Sleep -Milliseconds 300

    # Read the CSV defensively: PresentMon may still hold the file open right after exit, and an empty or
    # locked read must not masquerade as a wedged machine.
    $rows = 0
    if (Test-Path $OutFile) {
        try { $rows = @(Get-Content $OutFile -ErrorAction Stop | Select-Object -Skip 1).Count }
        catch { Write-Warning "Could not read ${OutFile}: $_" }
    }
    if ($rows -gt 0) { exit 0 }
    Write-Warning "No CSV rows in $OutFile. If this was the first run since boot, PresentMon may be wedged: reboot."
    exit 2
} finally {
    Stop-PresentMon
}
