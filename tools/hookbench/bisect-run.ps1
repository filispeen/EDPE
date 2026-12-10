# git bisect run helper: exit 0 (good) when the Map/Unmap overhead is under the threshold, 1 (bad)
# when over, 125 (skip) when the commit does not build.
#   git bisect run powershell -NoProfile -File <path>\bisect-run.ps1 -Metric map -Threshold 420
param([string]$Metric = 'map', [double]$Threshold = 420)
$sha = (git rev-parse --short=7 HEAD).Trim()
try {
    $row = & (Join-Path $PSScriptRoot 'bisect-step.ps1') -Commit $sha | Select-Object -Last 1
} catch {
    Write-Host "skip $sha : $_"
    exit 125
}
Write-Host $row
# Match the metric value in its own unit: map/rt report ns, mixed reports ms. The old pattern
# required 'ns' for every metric and missed negative overheads (faster-than-system) and the ms
# unit for -Metric mixed. The unit is captured but not compared: the threshold is in the row's
# own unit (ns for map/rt, ms for mixed), as documented in bisect-step.ps1's output format.
if ($row -notmatch "$Metric\s+(-?[\d.,]+)\s*(?:ns|ms)") { exit 125 }
$value = [double]($Matches[1] -replace ',', '')
if ($value -gt $Threshold) { exit 1 } else { exit 0 }
