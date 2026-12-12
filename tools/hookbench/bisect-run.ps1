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
# unit for -Metric mixed. The unit IS compared: -Threshold is always in ns, so an ms row is
# converted to ns before the comparison. Without this, -Metric mixed -Threshold 420 against a
# 0.500 ms overhead captured 0.500, compared 0.5 > 420 -> false 'good', when 0.5 ms = 500000
# ns is over any sane threshold. Capture the unit and scale.
if ($row -notmatch "$Metric\s+(-?[\d.,]+)\s*(ns|ms)") { exit 125 }
$value = [double]($Matches[1] -replace ',', '')
if ($Matches[2] -eq 'ms') { $value *= 1e6 }
if ($value -gt $Threshold) { exit 1 } else { exit 0 }
