# One bisect step: build dxgi.dll (Release) at a commit in a bisect worktree and run hookbench
# (map, rt and mixed phases, jitter off) against it. Prints the EDPE overhead per Map/Unmap pair
# and per OMSetRenderTargets against the system DLLs.
#
# In-tree CMake layout: builds happen in <repo>\build-bisect (one configure per commit, cached),
# and run.ps1 resolves the build by -BuildDir instead of a per-sha archive.
#
# usage: .\tools\hookbench\bisect-step.ps1 -Commit <sha> [-Worktree <path>] [-Rounds 2]
#
# The default worktree is .\hookbench-bisect (next to the repository, gitignored scratch), a
# detached checkout created on first use. Pass -Worktree to bisect in an existing checkout
# (your current repository works: -Commit HEAD reuses the tree you are in).
#>
param(
    [Parameter(Mandatory)][string]$Commit,
    [string]$Worktree = '',
    [int]$Rounds = 2,
    [int]$Frames = 200,
    # CMake generator. Default: honor an existing build cache's generator; otherwise 'Visual
    # Studio 17 2022' (Ninja is not assumed present).
    [string]$Generator = ''
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if (-not $Worktree) {
    $Worktree = Join-Path (Split-Path $root -Parent) 'hookbench-bisect'
    if (-not (Test-Path (Join-Path $Worktree '.git'))) {
        git -C $root worktree add -q --detach $Worktree $Commit
        if ($LASTEXITCODE -ne 0) { throw "could not create the bisect worktree $Worktree" }
        # EDPE keeps imgui as a submodule; a new worktree must populate it or configure fails.
        git -C $Worktree submodule update --init external/imgui | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "submodule init failed in $Worktree" }
    }
}
$sha = (git -C $Worktree rev-parse --short=7 $Commit).Trim()
$build = Join-Path $Worktree 'build-bisect'
$stamp = Join-Path $build 'bisect-sha.txt'

# Checkout FIRST, then rebuild unless the stamp proves this exact sha is already built. Keying
# on file existence alone would measure a previous commit's DLL under the new sha (the
# dirty-build misattribution class this harness exists to avoid).
git -C $Worktree checkout -q --detach $sha
if ($LASTEXITCODE -ne 0) { throw "checkout $sha failed" }
if ((Get-Content $stamp -ErrorAction SilentlyContinue).Trim() -ne $sha) {
    # Plain shells lack the MSVC environment (cl on PATH); wrap configure+build in vcvars when
    # present. Developer shells already have it - the wrapper is a no-op there.
    $vcvars = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
    $vsCommunity = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vcvars) -and (Test-Path $vsCommunity)) { $vcvars = $vsCommunity }
    $inDevShell = [bool](Get-Command cl -ErrorAction SilentlyContinue)
    function Invoke-BuildCmd([string]$cmd) {
        if ($inDevShell) { return & cmd /c $cmd 2>&1 }
        if (Test-Path $vcvars) { return & cmd /c "`"$vcvars`" >nul 2>&1 && $cmd" 2>&1 }
        return & cmd /c $cmd 2>&1
    }
    if (-not (Test-Path (Join-Path $build 'CMakeCache.txt'))) {
        if (-not $Generator) { $Generator = 'Visual Studio 17 2022' }
        # -A x64 selects the 64-bit toolset, but only for Visual Studio generators. Ninja and
        # NMake use the architecture already in the environment (vcvars64); passing -A to them
        # is an unrecognized option and fails the configure.
        $archFlag = if ($Generator -like 'Visual Studio*') { '-A x64' } else { '' }
        Invoke-BuildCmd "cmake -S `"$Worktree`" -B `"$build`" -G `"$Generator`" $archFlag" | Out-Null
        if ($LASTEXITCODE -ne 0) { throw 'configure failed' }
    } elseif ($Generator) {
        # Existing cache with a different generator: re-configure would clash; honor the cache.
        Write-Host "note: honoring existing build-cache generator, ignoring -Generator $Generator"
    }
    Invoke-BuildCmd "cmake --build `"$build`" --config Release --target EDPE_DXGI" | Out-Null
    if ($LASTEXITCODE -ne 0) {
        # Re-configure once: CMakeLists may have changed between commits.
        Invoke-BuildCmd "cmake -S `"$Worktree`" -B `"$build`"" | Out-Null
        Invoke-BuildCmd "cmake --build `"$build`" --config Release --target EDPE_DXGI" | Select-Object -Last 20
        if ($LASTEXITCODE -ne 0) { throw "build of $sha failed" }
    }
    Set-Content -Path $stamp -Value $sha -Encoding ascii
}

$out = Join-Path $PSScriptRoot "out\bisect\$sha"
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
& (Join-Path $PSScriptRoot 'run.ps1') -BuildDir $build -Builds current -SwitchBuilds @() -Rounds $Rounds -Frames $Frames `
    -Warmup 40 -Jitter 0 -Phases 'mixed,map,rt' -OutDir $out | Out-Null
$lines = Get-Content (Join-Path $out 'results.jsonl') | ForEach-Object { $_ | ConvertFrom-Json }
function Get-Med($cfg, $phase) {
    $v = @($lines | Where-Object { $_.label.Split('|')[0] -eq $cfg -and $_.phase -eq $phase } |
        ForEach-Object { $_.submit_ms.median } | Sort-Object)
    if ($v.Count -eq 0) { throw "Get-Med: no '$phase' records for config '$cfg' in results.jsonl - refusing to report 0" }
    return $v[[int][math]::Floor(($v.Count - 1) / 2)]
}
function Get-CallCount($cfg, $phase) {
    # The call count is the record's own field for that phase (maps for map, rts for rt), read
    # from the same results.jsonl that produced the median. Hardcoded 1900/120 were ~8% off the
    # preset-day counts (1879 maps, 111 RTs), so rtNs/mapNs were wrong by the same factor.
    $rec = @($lines | Where-Object { $_.label.Split('|')[0] -eq $cfg -and $_.phase -eq $phase } | Select-Object -First 1)
    if ($rec.Count -eq 0) { throw "Get-CallCount: no '$phase' record for config '$cfg'" }
    $n = if ($phase -eq 'map') { $rec[0].maps } elseif ($phase -eq 'rt') { $rec[0].rts } else { throw "Get-CallCount: no per-call count for phase '$phase'" }
    if (-not $n -or $n -le 0) { throw "Get-CallCount: '$phase' count is zero for config '$cfg'" }
    return [int]$n
}
$cfg = 'current'  # run.ps1 stages -BuildDir as the config named 'current'; the sha labels the row, not the config
$mapNs = ((Get-Med $cfg 'map') - (Get-Med 'system' 'map')) * 1e6 / (Get-CallCount $cfg 'map')
$rtNs = ((Get-Med $cfg 'rt') - (Get-Med 'system' 'rt')) * 1e6 / (Get-CallCount $cfg 'rt')
$mixMs = (Get-Med $cfg 'mixed') - (Get-Med 'system' 'mixed')
$subject = (git -C $Worktree log -1 --format=%s $sha).Trim()
$row = '{0}  map {1,6:N1} ns  rt {2,6:N1} ns  mixed {3,6:N3} ms  {4}' -f $sha, $mapNs, $rtNs, $mixMs, $subject
Add-Content (Join-Path $PSScriptRoot 'out\bisect\log.txt') $row
$row
