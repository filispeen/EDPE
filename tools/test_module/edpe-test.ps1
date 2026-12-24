<#
.SYNOPSIS
Build, deploy and collect results for the EDPE in-game developer test module.
Refs that carry tools/test_module/ build tracked: one cmake -DEDPE_BUILD_TEST_MODULE=ON, no injection.
Older refs build in a throwaway worktree with the debug hook applied (apply_hook.py), so no test
code can reach a pull request even on pre-test-module branches.

.DESCRIPTION
One driver for the whole workflow. Refs that carry tools/test_module/ build tracked: one cmake
configure with EDPE_BUILD_TEST_MODULE=ON, no injection. Older refs build in a throwaway worktree with
the debug hook applied (apply_hook.py), so no test code can reach a pull request even on
pre-test-module branches.

Commands:
  Status   Show the resolved paths, whether a test build is deployed, and the available builds.
  Build    Build -Ref (default: HEAD of -RepoDir) with the hook and the module, into a per-commit build archive.
  Deploy   Build if needed, back up the game folder files this script manages, copy the build, patch edpe.ini
           key by key, and write edpe_debug.ini. The game must be closed.
  Collect  Copy new self-test reports, capture folders and logs from the game folder into -OutDir.
  Restore  Remove the deployed files and put the backed-up originals back.

Nothing is read from or written to a fixed location: every path is a parameter, an environment variable or
auto-detected, and is printed by Status.

.PARAMETER Ref
Branch, tag or commit to test. Default: the commit checked out in -RepoDir.

.PARAMETER RepoDir
EDPE checkout to build from. Default: the repository that contains this script.

.PARAMETER GameDir
Folder with EliteDangerous64.exe. Default: $env:EDPE_GAME_DIR, then the Steam library (registry + libraryfolders.vdf).

.PARAMETER WorkDir
Throwaway worktree, build archive and game-file backups. Default: $env:EDPE_TEST_DIR, then $env:LOCALAPPDATA\edpe-test.
Set EDPE_TEST_DIR when the script also runs from a packaged (MSIX) app: such apps redirect writes under
%LOCALAPPDATA% to a private folder, so a normal terminal would not see the same archives and backups.

.PARAMETER OutDir
Where Collect writes results. Default: .\edpe-test-results

.PARAMETER ExternalDir
The external\ folder (SDKs, imgui) shared with the worktree through a junction. Default: <RepoDir>\external, or the main checkout's external\ when RepoDir is a linked worktree.

.PARAMETER Backend
Upscaler selected at game start: Bypass, DLSS, FSR3, TAA or BasicTaa. Default FSR3. Maps to edpe.ini
[Upscaler] Backend id 0..4 (UpscalerBackend, src/temporal_inputs.h). There is no Backend=5:
FSR 4.1.2 is the AMD provider's runtime choice, selected via CaptureProvider in edpe_debug.ini
(-CaptureProvider), never through the ini backend id. BasicTaa runs at native resolution only
(mode 1): pair it with -Mode NativeAA.

.PARAMETER StartDelay
Upscaler frames to wait before an AutoRun self-test starts. Default 3600 (about 20 to 30 seconds of rendering). The count starts when the upscaler first runs, so a short delay can start the test while the scene is still settling after a load.

.PARAMETER Rounds
Times the option list runs (module default 2). 0 keeps the default.

.PARAMETER RunStress
Add the provider switch stress test and a settle block after the measurements.

.PARAMETER Capture
Start one scripted frame generation capture after StartDelay frames instead of the self-test (AutoCapture=1).
PresentMon must be installed; see -PresentMonPath. Cannot be combined with -AutoRun.

.PARAMETER CaptureProvider
AMD provider for -Capture: FSR4 (default) or FSR31.

.PARAMETER CaptureSequence
Capture schedule as state:seconds[:menu] phases, for example 'off:15:m1,off:20:m0,on:15:m0,off:20:m0'. Default: the module's.

.PARAMETER PresentMonPath
PresentMon executable for captures. Default: the module's (AMD Software's PresentMon-x64.exe).

.PARAMETER DebugKey
Extra edpe_debug.ini [Debug] keys as 'Key=Value', for example 'CaptureSequence=off:20,on:20,off:40' or 'PresentMonPath=D:\tools\PresentMon.exe'.

.PARAMETER NoDev
Deploy as a clean release: EDPE_DXGI and the SDK runtimes only. The debug module (edpe_debug.dll) is not copied,
any deployed copy is removed, and [Overlay] DEV=0 is written so the host hook stays dormant. Cannot be combined
with -ModuleOnly, -AutoRun, -Capture or -DebugKey (those all need the module).

.PARAMETER Forensics
Legacy pre-test-module injection only: apply the extra crash-forensics edits from apply_hook.py (a guard in
PerfTracker that logs and recovers from corrupt state). The script lives in the private analysis repo
(tools/apply_hook.py), not in this branch; -Forensics needs -ExternalDir-free legacy builds and fails if the
script is absent. Off by default, because it can hide the bug it is meant to find.

.PARAMETER Force
Allow Build to wipe a non-empty plain (non-junction) external\ folder inside the harness's own
src-<sha> export directory. Without it the harness refuses and names the path; a junction there
is unlinked safely either way, so this only ever concerns foreign content.

.EXAMPLE
.\edpe-test.ps1 Status

.EXAMPLE
.\edpe-test.ps1 Deploy -Ref my-feature-branch -AutoRun -AutoExit

.EXAMPLE
.\edpe-test.ps1 Deploy -Ref my-feature-branch -ModuleOnly      # swap in a newer module, keep the backup

.EXAMPLE
.\edpe-test.ps1 Deploy -Ref my-feature-branch -Capture -CaptureProvider FSR31

.EXAMPLE
.\edpe-test.ps1 Collect -Scene "main menu"

.EXAMPLE
.\edpe-test.ps1 Restore
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)][ValidateSet('Status', 'Build', 'Deploy', 'Collect', 'Restore')][string]$Command = 'Status',
    [string]$Ref,
    [string]$RepoDir,
    [string]$GameDir,
    [string]$WorkDir,
    [string]$OutDir,
    [string]$ExternalDir,
    [ValidateSet('NativeAA', 'Quality', 'Balanced', 'Performance', 'UltraPerformance')][string]$Mode = 'Performance',
    [ValidateSet('Bypass', 'DLSS', 'FSR3', 'TAA', 'BasicTaa')][string]$Backend = 'FSR3',
    [ValidateRange(0.0, 1.0)][double]$Sharpness = 0.0,
    [switch]$EdpeProfiler,
    [switch]$AutoRun,
    [switch]$AutoExit,
    [int]$StartDelay = 3600,
    [int]$Warm = 120,
    [int]$Hold = 600,
    [int]$Stress = 600,
    [int]$Rounds = 0,
    [switch]$RunStress,
    [switch]$Capture,
    [ValidateSet('FSR4', 'FSR31')][string]$CaptureProvider = 'FSR4',
    [string]$CaptureSequence = '',
    [string]$PresentMonPath = '',
    [string[]]$DebugKey = @(),
    [switch]$NoBuild,
    [switch]$NoDev,
    [switch]$ModuleOnly,
    [switch]$Forensics,
    # Wipe a non-empty plain (non-junction) external\ in the harness's own src-<sha> export dir
    # instead of refusing; only ever foreign content.
    [switch]$Force,
    [string]$Scene = ''
)
$ErrorActionPreference = 'Stop'
$inv = [System.Globalization.CultureInfo]::InvariantCulture

# Files this script may replace in the game folder. Everything else is left alone.
$managedFiles = @('dxgi.dll', 'edpe.ini', 'amd_fidelityfx_loader_dx12.dll', 'amd_fidelityfx_upscaler_dx12.dll',
    'amd_fidelityfx_framegeneration_dx12.dll', 'nvngx_dlss.dll', 'edpe_debug.dll', 'edpe_debug.ini')
$backendIds = @{ Bypass = 0; DLSS = 1; FSR3 = 2; TAA = 3; BasicTaa = 4 }  # UpscalerBackend (src/temporal_inputs.h): 0..4. FSR4 is not an ini backend id - it is selected by the AMD provider at runtime (EDPE_DEBUG_PROVIDER_FSR4 in edpe_debug.ini), never as Backend=5. BasicTaa runs at native resolution only (mode 1): the self-test refuses it at a reduced scale, so pair it with -Mode NativeAA.
$modeIds = @{ NativeAA = 1; Quality = 2; Balanced = 3; Performance = 4; UltraPerformance = 5 }  # UpscaleMode (src/temporal_inputs.h): 0..5; Native(0) is the bypass presentation, not a reconstruction mode - Backend=Bypass covers it.

# ---------------------------------------------------------------- helpers

function Invoke-Native([string]$exe, [string[]]$arguments) {
    & $exe @arguments
    if ($LASTEXITCODE -ne 0) { throw "$exe $($arguments -join ' ') failed with exit code $LASTEXITCODE" }
}

function Assert-Tool([string]$name, [string]$hint) {
    if (-not (Get-Command $name -ErrorAction SilentlyContinue)) { throw "'$name' was not found on PATH. $hint" }
}

function Resolve-RepoDir {
    if ($RepoDir) { return (Resolve-Path $RepoDir).Path }
    $top = (& git -C $PSScriptRoot rev-parse --show-toplevel 2>$null)
    if ($LASTEXITCODE -ne 0 -or -not $top) { throw 'Not inside a git checkout. Pass -RepoDir <EDPE checkout>.' }
    return (Resolve-Path $top.Trim()).Path
}

function Find-GameDir {
    if ($GameDir) { return $GameDir }
    if ($env:EDPE_GAME_DIR) { return $env:EDPE_GAME_DIR }
    $libraries = @()
    $steam = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
    if ($steam) {
        $steam = $steam -replace '/', '\'
        $libraries += $steam
        $vdf = Join-Path $steam 'steamapps\libraryfolders.vdf'
        if (Test-Path $vdf) {
            foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) { $libraries += ($m.Groups[1].Value -replace '\\\\', '\') }
        }
    }
    foreach ($lib in $libraries) {
        foreach ($product in 'elite-dangerous-odyssey-64', 'elite-dangerous-64') {
            $p = Join-Path $lib "steamapps\common\Elite Dangerous\Products\$product"
            if (Test-Path (Join-Path $p 'EliteDangerous64.exe')) { return $p }
        }
    }
    return $null
}

function Assert-GameDir([string]$dir) {
    if (-not $dir) { throw 'Game folder not found. Pass -GameDir or set $env:EDPE_GAME_DIR (the folder with EliteDangerous64.exe).' }
    if (-not (Test-Path (Join-Path $dir 'EliteDangerous64.exe'))) { throw "EliteDangerous64.exe not found in: $dir" }
}

function Assert-GameClosed {
    if (Get-Process EliteDangerous64 -ErrorAction SilentlyContinue) { throw 'Close the game first (EliteDangerous64.exe is running).' }
}

# Sets [section] key=value in an ini file, keeping every other line. Adds the key or the section when missing.
function Set-IniValue([string]$path, [string]$section, [string]$key, [string]$value) {
    $lines = New-Object System.Collections.Generic.List[string]
    if (Test-Path $path) { foreach ($l in [IO.File]::ReadAllLines($path)) { $lines.Add($l) } }
    $inSection = $false; $sectionEnd = -1; $done = $false
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $t = $lines[$i].Trim()
        if ($t -match '^\[(.+)\]$') {
            if ($inSection) { $sectionEnd = $i; break }
            $inSection = ($Matches[1] -ieq $section)
            continue
        }
        if ($inSection -and $t -match '^([^;=\s][^=]*?)\s*=') {
            if ($Matches[1] -ieq $key) { $lines[$i] = "$key=$value"; $done = $true; break }
        }
    }
    if (-not $done) {
        if ($inSection -and $sectionEnd -lt 0) { $lines.Add("$key=$value") }
        elseif ($sectionEnd -ge 0) { $lines.Insert($sectionEnd, "$key=$value") }
        else { $lines.Add("[$section]"); $lines.Add("$key=$value") }
    }
    [IO.File]::WriteAllLines($path, $lines, (New-Object System.Text.UTF8Encoding($false)))
}

function Resolve-Sha([string]$repo, [string]$ref) {
    $target = if ($ref) { $ref } else { 'HEAD' }
    $sha = (& git -C $repo rev-parse --short=7 "$target^{commit}" 2>$null)
    if ($LASTEXITCODE -ne 0 -or -not $sha) { throw "Cannot resolve '$target' in $repo." }
    $sha = $sha.Trim()
    # Every caller passes this to cat-file / worktree add / checkout: a 40-char hex is the
    # only form that cannot be re-resolved to something else between here and there.
    if ($sha -notmatch '^[0-9a-f]{7,40}$') { throw "Resolved ref is not a hex commit: '$sha'." }
    return $sha
}

function Get-ArchiveDir([string]$sha) {
    $suffix = if ($Forensics) { '-forensics' } else { '' }
    return Join-Path $work "builds\$sha$suffix"
}

# ---------------------------------------------------------------- build

function Invoke-Build([string]$repo, [string]$sha) {
    Assert-Tool git 'Install Git.'
    Assert-Tool cmake 'Install CMake (see BUILD.md) and run from an x64 Developer PowerShell.'
    $archive = Get-ArchiveDir $sha

    # Tracked test module: on a ref whose tools/test_module/ is in the tree, the whole thing is
    # one cmake configure with EDPE_BUILD_TEST_MODULE=ON - no worktree, no apply_hook.py. dxgi.dll
    # gets the host hook (debug_hook.cpp/debug_dred.cpp) and the EDPE_*ForTest exports;
    # edpe_debug.dll builds next to it. Pre-test-module refs fall through to the injection path
    # below, unchanged: it is how old branches (and --forensics) are still built.
    # Detection = debug_hook.cpp: the tracked build is defined by compiling it into the proxy.
    # There is no tools/test_module/CMakeLists.txt: edpe_debug is a root-CMake target, so that
    # path never exists and the probe would silently fall every tracked ref into injection.
    & git -C $repo cat-file -e "${sha}:tools/test_module/debug_hook.cpp" 2>$null
    $tracked = ($sha -match '^[0-9a-f]{7,40}$') -and ($LASTEXITCODE -eq 0)
    if ($tracked -and -not $Forensics) {
        # Build root in the harness WorkDir, not in the checkout: one place for build caches,
        # and a stale cache can never disagree with the legacy path's worktree build.
        $build = Join-Path $work 'build-test'
        # Offline suite BEFORE configure+build: a failing test suite must abort before $archive is
        # created or overwritten (no untested binaries under builds\$sha). Guard required: ctest
        # exits 0 on a fresh tree with no CTestTestfile.cmake - "No tests were found!!!" is not
        # an error there (B2 probed 2026-12-15: empty dir, exit 0) - so only run ctest where a
        # configured suite already exists. When HEAD differs from $sha the export below is built;
        # its suite runs there before $archive. When HEAD equals $sha the checkout builds into a
        # fresh $build with no suite to run first: the post-build ctest is the backstop there.
        # The GPU tests (fg/presenter/fsr_fg, upscaler_dejitter) can reset the adapter mid-suite;
        # this harness must not be a way to hang a box. test_module_report is the only test that
        # needs no GPU and no desktop session.
        $suiteRun = $false
        if (Test-Path (Join-Path $build 'CTestTestfile.cmake')) {
            Invoke-Native ctest @('--test-dir', $build, '-C', 'Release', '-R', 'test_module_report', '--output-on-failure')
            $suiteRun = $true
        }
        # -Ref must reach the compiler: if HEAD differs from $sha, export that commit to a clean
        # directory (git archive = tracked files only) and build from it. Building the checkout at
        # HEAD would archive different sources under builds\$sha - a mislabeled binary.
        $src = $repo
        # rev-parse accepts tags and branch names; compare full shas or every named -Ref would
        # take the archive path and fail on a nonexistent src-<tag> directory.
        $headSha = ((& git -C $repo rev-parse HEAD 2>$null) -join '').Trim()
        if ($LASTEXITCODE -ne 0) { throw "cannot resolve HEAD in $repo (git rev-parse HEAD failed with exit code $LASTEXITCODE)" }  # a git failure must not silently build the working checkout
        $shaFull = ((& git -C $repo rev-parse "$sha^{commit}" 2>$null) -join '').Trim()
        if ($LASTEXITCODE -ne 0) { throw "cannot resolve $sha to a commit in $repo" }
        if ($headSha -ne $shaFull) {
            $src = Join-Path $work "src-$sha"
            # Handle external\ BEFORE Remove-Item -Recurse: PS 5.1 follows junctions and would wipe
            # $ext in the main repo. Check the ReparsePoint attribute (LinkType does not exist in
            # 5.1). Delete() unlinks without touching the target; an empty plain stub is removed;
            # a non-empty plain dir is foreign content and needs -Force.
            $extLink = Join-Path $src 'external'
            if (Test-Path $extLink) {
                $extItem = Get-Item $extLink -Force
                if ($extItem.Attributes -band [IO.FileAttributes]::ReparsePoint) { $extItem.Delete() }
                elseif (-not (Get-ChildItem $extLink -Force)) { Remove-Item $extLink -Force }
                elseif (-not $Force) { throw "refusing to delete non-empty $extLink (not a junction): pass -Force to wipe it" }
            }
            if (Test-Path $src) { Remove-Item $src -Recurse -Force }
            New-Item -ItemType Directory -Force $src | Out-Null
            # Expand-Archive takes a file path, not piped zip bytes: write the archive first (-o).
            $zip = Join-Path $work "src-$sha.zip"
            try {
                & git -C $repo archive --format=zip -o $zip $sha
                if ($LASTEXITCODE -ne 0) { throw "git archive $sha failed with exit code $LASTEXITCODE" }
                # Expand-Archive is a cmdlet: it throws on failure and never sets $LASTEXITCODE
                # (verified: throw under ErrorActionPreference=Stop, $LASTEXITCODE keeps the stale
                # native exit code). The throw is the failure signal; no exit-code test here.
                Expand-Archive -Path $zip -DestinationPath $src -Force
            } finally {
                # The temp zip is spent once extracted: deleted on success AND on every throw.
                Remove-Item $zip -Force -ErrorAction SilentlyContinue
            }
            if (-not (Test-Path (Join-Path $src 'CMakeLists.txt'))) { throw "git archive of $sha produced no CMakeLists.txt in $src" }
            # external\ (SDKs, imgui) is not tracked: the export carries no content there — git
            # archive materializes submodule paths (external\imgui) as plain stub folders, often
            # non-empty (.gitfile from $sha's tree), never the SDKs themselves. Junction the
            # checkout's copy so cmake finds it, mirroring the worktree path below.
            $ext = if ($ExternalDir) { $ExternalDir } else { Join-Path $repo 'external' }
            if (-not (Test-Path $ext) -and -not $ExternalDir) {
                $common = (& git -C $repo rev-parse --git-common-dir 2>$null)
                if ($LASTEXITCODE -eq 0 -and $common) {
                    $main = Split-Path ([IO.Path]::GetFullPath([IO.Path]::Combine($repo, $common))) -Parent
                    if (Test-Path (Join-Path $main 'external')) { $ext = Join-Path $main 'external' }
                }
            }
            # git archive makes the submodule path a plain stub (may hold its .gitfile). Clear
            # children, drop the folder: New-Item -ItemType Junction fails on an existing path.
            # A reparse point here is foreign — Delete() it, never Remove-Item -Recurse (5.1 follows into $ext).
            if (Test-Path $extLink) {
                $extItem = Get-Item $extLink -Force
                if ($extItem.Attributes -band [IO.FileAttributes]::ReparsePoint) { $extItem.Delete() }
                else {
                    Get-ChildItem $extLink -Force | Remove-Item -Recurse -Force
                    if (-not (Get-ChildItem $extLink -Force)) { Remove-Item $extLink -Force }
                }
            }
            if (Test-Path $ext) { New-Item -ItemType Junction -Path $extLink -Target $ext | Out-Null }
            else { throw "external folder not found: $ext. Run 'git submodule update --init --recursive' and fetch the SDKs as BUILD.md describes, or pass -ExternalDir." }
            # One build dir per source tree: a cache configured for $repo refuses -S src-$sha.
            $build = Join-Path $work "build-test-$sha"
            if (-not $suiteRun) {
                # First build of this sha and HEAD differs from it: run the offline gate from this
                # clean export now - before $archive is written.
                Invoke-Native cmake @('-S', $src, '-B', $build, '-A', 'x64', '-DEDPE_BUILD_TEST_MODULE=ON')
                Invoke-Native cmake @('--build', $build, '--config', 'Release', '--target', 'test_module_report_test', '--parallel')
                Invoke-Native ctest @('--test-dir', $build, '-C', 'Release', '-R', 'test_module_report', '--output-on-failure')
                $suiteRun = $true
            }
        }
        Invoke-Native cmake @('-S', $src, '-B', $build, '-A', 'x64', '-DEDPE_BUILD_TEST_MODULE=ON')
        Invoke-Native cmake @('--build', $build, '--config', 'Release', '--target', 'EDPE_DXGI', 'edpe_debug', 'test_module_report_test', '--parallel')
        New-Item -ItemType Directory -Force $archive | Out-Null
        $out = Join-Path $build 'Release'
        Copy-Item (Join-Path $out 'dxgi.dll') $archive -Force
        Copy-Item (Join-Path $out 'edpe_debug.dll') $archive -Force
        foreach ($f in 'amd_fidelityfx_loader_dx12.dll', 'amd_fidelityfx_upscaler_dx12.dll', 'amd_fidelityfx_framegeneration_dx12.dll', 'nvngx_dlss.dll') {
            if (Test-Path (Join-Path $out $f)) { Copy-Item (Join-Path $out $f) $archive -Force }
        }
        if (Test-Path (Join-Path $out 'D3D12\D3D12Core.dll')) {
            New-Item -ItemType Directory -Force (Join-Path $archive 'D3D12') | Out-Null
            Copy-Item (Join-Path $out 'D3D12\D3D12Core.dll') (Join-Path $archive 'D3D12') -Force
        }
        # from $src so edpe.ini.default matches the built binaries; $repo may sit on a different commit.
        if (Test-Path (Join-Path $src 'edpe.ini')) { Copy-Item (Join-Path $src 'edpe.ini') (Join-Path $archive 'edpe.ini.default') -Force }
        $branch = (& git -C $repo name-rev --name-only --no-undefined $sha 2>$null)
        if ($LASTEXITCODE -ne 0) { $branch = '' }  # tolerated: build.txt name= is intentional-empty, not error text
        Set-Content (Join-Path $archive 'build.txt') @("commit=$sha", "name=$branch", 'hook=tracked-probes', "built=$(Get-Date -Format s)") -Encoding ascii
        # Backstop ctest: when HEAD differs from $sha the suite already ran from the clean export
        # before $archive was written; when HEAD equals $sha this is the first gate (fresh build
        # dir at the top of the block has no suite, and ctest exits 0 there - B2). Offline only:
        # the GPU tests (fg/presenter/fsr_fg, upscaler_dejitter) can reset the adapter mid-suite;
        # this harness must not be a way to hang a box. test_module_report is the only test that
        # needs no GPU and no desktop session.
        Invoke-Native ctest @('--test-dir', $build, '-C', 'Release', '-R', 'test_module_report', '--output-on-failure')
        "Built $sha with the tracked test module (EDPE_BUILD_TEST_MODULE=ON): $archive"
        return
    }

    Assert-Tool python 'Install Python 3 (used by apply_hook.py (legacy) and the capture timeline in Collect).'
    $wt = Join-Path $work 'worktree'
    New-Item -ItemType Directory -Force $work | Out-Null

    # 1. Throwaway worktree, detached so no branch ref is ever touched.
    if (-not (Test-Path (Join-Path $wt '.git'))) {
        Invoke-Native git @('-C', $repo, 'worktree', 'add', '--detach', $wt, $sha)
    } else {
        Invoke-Native git @('-C', $wt, 'reset', '--hard', '-q')
        Invoke-Native git @('-C', $wt, 'clean', '-fdq', '--', 'src', 'tests')
        Invoke-Native git @('-C', $wt, 'checkout', '--detach', '-q', $sha)
    }

    # 2. external\ holds the SDKs and imgui and is not tracked: share the checkout's copy with a junction.
    $ext = if ($ExternalDir) { $ExternalDir } else { Join-Path $repo 'external' }
    if (-not (Test-Path $ext) -and -not $ExternalDir) {
        # A linked worktree has no external\ of its own: use the one in the main checkout of the same repository.
        $common = (& git -C $repo rev-parse --git-common-dir 2>$null)
        if ($LASTEXITCODE -eq 0 -and $common) {
            $main = Split-Path ([IO.Path]::GetFullPath([IO.Path]::Combine($repo, $common))) -Parent
            if (Test-Path (Join-Path $main 'external')) { $ext = Join-Path $main 'external' }
        }
    }
    if (-not (Test-Path $ext)) { throw "external folder not found: $ext. Run 'git submodule update --init --recursive' and fetch the SDKs as BUILD.md describes, or pass -ExternalDir." }
    $link = Join-Path $wt 'external'
    $isJunction = (Test-Path $link) -and ((Get-Item $link -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)
    if (-not $isJunction) {
        # r10: never Remove-Item -Recurse a plain directory here: if the path became a real dir it
        # holds SDK content and recursion wipes it. Refuse unless empty; -Force wipes deliberately.
        if (Test-Path $link) {
            if ((Get-ChildItem $link -Force)) {
                if (-not $Force) { throw "refusing to delete non-empty $link (not a junction): pass -Force to wipe it" }
                Remove-Item $link -Recurse -Force
            } else {
                Remove-Item $link -Force
            }
        }
        New-Item -ItemType Junction -Path $link -Target $ext | Out-Null
    }

    # 3. Hook. The patcher lives in the private analysis repo (GPU_Performance_Analysis/tools/
    # apply_hook.py), not in this branch: tracked refs never need it, legacy refs only reach this
    # path with -Forensics. Fails loudly if the tree drifted from the anchors.
    $hookScript = Join-Path (Split-Path (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) -Parent) 'tools\apply_hook.py'
    if (-not (Test-Path $hookScript)) { throw "apply_hook.py not found at $hookScript. The patcher is not part of this branch (owner decision): legacy injection builds need the private analysis-repo copy, or build a tracked ref instead." }
    $hookArgs = @('-I', $hookScript, $wt)
    if ($Forensics) { $hookArgs += '--forensics' }
    Invoke-Native python $hookArgs

    # 4. Proxy (legacy injection path: pre-test-module refs only). The standalone module build
    # (module_standalone\CMakeLists.txt) was removed from this branch: the tracked build
    # (EDPE_BUILD_TEST_MODULE=ON, taken by every ref that carries tools/test_module/debug_hook.cpp)
    # builds edpe_debug.dll as a root-CMake target. A ref that reaches this line has no
    # debug_hook.cpp, so there is no module to build here: the proxy alone. Legacy refs that
    # still need edpe_debug.dll must build it from a pre-removal ref of this script.
    Invoke-Native cmake @('-S', $wt, '-B', (Join-Path $wt 'build'), '-A', 'x64')
    Invoke-Native cmake @('--build', (Join-Path $wt 'build'), '--config', 'Release', '--target', 'EDPE_DXGI', '--parallel')

    # 5. Archive what Deploy needs, so a build can be redeployed without rebuilding.
    New-Item -ItemType Directory -Force $archive | Out-Null
    $out = Join-Path $wt 'build\Release'
    Copy-Item (Join-Path $out 'dxgi.dll') $archive -Force
    # The module archive entry is optional on this path: edpe_debug.dll builds only from the
    # tracked root-CMake target (module_standalone was removed with this script's tracked build).
    # Deploy treats a missing edpe_debug.dll as "no module" (Test-Path per file).
    if (Test-Path (Join-Path $wt 'build-debug\Release\edpe_debug.dll')) {
        Copy-Item (Join-Path $wt 'build-debug\Release\edpe_debug.dll') $archive -Force
    }
    foreach ($f in 'amd_fidelityfx_loader_dx12.dll', 'amd_fidelityfx_upscaler_dx12.dll', 'amd_fidelityfx_framegeneration_dx12.dll', 'nvngx_dlss.dll') {
        if (Test-Path (Join-Path $out $f)) { Copy-Item (Join-Path $out $f) $archive -Force }
    }
    if (Test-Path (Join-Path $out 'D3D12\D3D12Core.dll')) {
        New-Item -ItemType Directory -Force (Join-Path $archive 'D3D12') | Out-Null
        Copy-Item (Join-Path $out 'D3D12\D3D12Core.dll') (Join-Path $archive 'D3D12') -Force
    }
    if (Test-Path (Join-Path $wt 'edpe.ini')) { Copy-Item (Join-Path $wt 'edpe.ini') (Join-Path $archive 'edpe.ini.default') -Force }
    $branch = (& git -C $repo name-rev --name-only --no-undefined $sha 2>$null)
    if ($LASTEXITCODE -ne 0) { $branch = '' }  # tolerated: build.txt name= is intentional-empty, not error text (same guard as the tracked path)
    Set-Content (Join-Path $archive 'build.txt') @("commit=$sha", "name=$branch", "hook=$(if ($Forensics) { 'forensics' } else { 'standard' })", "built=$(Get-Date -Format s)") -Encoding ascii
    "Built $sha with the debug hook: $archive"
}

# ---------------------------------------------------------------- deploy

function Invoke-Deploy([string]$repo, [string]$sha, [string]$game) {
    Assert-GameDir $game
    Assert-GameClosed
    $archive = Get-ArchiveDir $sha
    if (-not (Test-Path (Join-Path $archive 'dxgi.dll'))) {
        if ($NoBuild) { throw "No build archive for $sha in $archive and -NoBuild was given." }
        Invoke-Build $repo $sha
        # A minutes-long build is time for the game to come back up; copying into a live game
        # folder fails halfway through, with files half replaced. Re-check before we touch it.
        Assert-GameClosed
    }

    $backupRoot = Join-Path $work 'game-backup'
    $marker = Join-Path $backupRoot 'LATEST.txt'
    $alreadyDeployed = Test-Path (Join-Path $game 'edpe_debug.dll')
    if (-not $alreadyDeployed) {
        # First deploy since the last Restore: save the originals. A second deploy must not overwrite this backup
        # with files this script put there, so it is skipped while a test build is in place.
        $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
        $backup = Join-Path $backupRoot $stamp
        New-Item -ItemType Directory -Force $backup | Out-Null
        $saved = @()
        foreach ($f in $managedFiles) {
            $p = Join-Path $game $f
            if (Test-Path $p) { Copy-Item $p (Join-Path $backup $f) -Force; $saved += $f }
        }
        if (Test-Path (Join-Path $game 'D3D12')) { Copy-Item (Join-Path $game 'D3D12') (Join-Path $backup 'D3D12') -Recurse -Force; $saved += 'D3D12\' }
        Set-Content (Join-Path $backup 'backed-up.txt') $saved -Encoding ascii
        Set-Content $marker $stamp -Encoding ascii
        "Backed up the original files to $backup"
    } elseif (-not (Test-Path $marker)) {
        throw 'A test build is already in the game folder but there is no backup record. Restore it by hand (verify the files), then deploy again.'
    } else {
        'A test build is already deployed: keeping the existing backup.'
    }
    if ($NoDev -and $alreadyDeployed) { 'Clean release deploy over a test build: the module is removed and DEV=0; the backup of your originals stays in place until Restore.' }

    $files = if ($ModuleOnly) { @('dxgi.dll', 'edpe_debug.dll') } elseif ($NoDev) { $managedFiles | Where-Object { $_ -notin 'edpe.ini', 'edpe_debug.ini', 'edpe_debug.dll' } } else { $managedFiles | Where-Object { $_ -notin 'edpe.ini', 'edpe_debug.ini' } }
    foreach ($f in $files) {
        $src = Join-Path $archive $f
        if (Test-Path $src) { Copy-Item $src $game -Force }
        elseif ($f -eq 'edpe_debug.dll') {
            # Named throw: a silent skip here deploys dxgi.dll with DEV=1 while the host hook
            # looks for edpe_debug.dll and finds an old or absent module - a confusing half-deploy.
            throw "-ModuleOnly needs edpe_debug.dll in $archive but it is not there. Re-run Build without -NoBuild."
        }
    }
    if (-not $ModuleOnly -and (Test-Path (Join-Path $archive 'D3D12\D3D12Core.dll'))) {
        New-Item -ItemType Directory -Force (Join-Path $game 'D3D12') | Out-Null
        Copy-Item (Join-Path $archive 'D3D12\D3D12Core.dll') (Join-Path $game 'D3D12') -Force
    }

    # edpe.ini: patch only what the test needs. The user's other settings stay as they are.
    $ini = Join-Path $game 'edpe.ini'
    if (-not (Test-Path $ini) -and (Test-Path (Join-Path $archive 'edpe.ini.default'))) { Copy-Item (Join-Path $archive 'edpe.ini.default') $ini }
    if (-not $ModuleOnly) {
        # The ini backend is always a valid UpscalerBackend id from $backendIds (0..4): the
        # harness never writes Backend=5. FSR 4.1.2 vs 3.1.2 is the AMD provider's runtime
        # choice, selected through CaptureProvider in edpe_debug.ini (below), never Backend=5.
        Set-IniValue $ini 'Upscaler' 'Backend' $backendIds[$Backend]
        Set-IniValue $ini 'Upscaler' 'Mode' $modeIds[$Mode]
        Set-IniValue $ini 'Upscaler' 'Sharpness' $Sharpness.ToString('0.00', $inv)
        Set-IniValue $ini 'Overlay' 'EnableProfiler' $(if ($EdpeProfiler) { 1 } else { 0 })
    }
    # -ModuleOnly must not modify edpe.ini (docs/developer-test-harness.md). A missing edpe.ini
    # is still seeded from edpe.ini.default above: creating a missing file is not modifying one.
    if ($NoDev) { Set-IniValue $ini 'Overlay' 'DEV' 0 } elseif (-not $ModuleOnly) { Set-IniValue $ini 'Overlay' 'DEV' 1 }    # dev mode: the hook loads edpe_debug.dll when DEV=1 ([Overlay] first, [General] fallback per config.h)

    $name = (Get-Content (Join-Path $archive 'build.txt') | Where-Object { $_ -like 'name=*' } | Select-Object -First 1) -replace '^name=', ''
    if (-not $name -or $name -eq 'undefined') { Write-Verbose "build.txt name= is empty (name-rev found no branch for $sha): the Build tag falls back to the bare sha" }
    $build = if ($name -and $name -ne 'undefined') { "$name@$sha" } else { $sha }
    if (-not $NoDev) {
        $debugIni = @("[Debug]", "AutoRun=$(if ($AutoRun) { 1 } else { 0 })", "AutoExit=$(if ($AutoExit) { 1 } else { 0 })",
            "StartDelay=$StartDelay", "WarmFrames=$Warm", "HoldFrames=$Hold", "RunStress=$(if ($RunStress) { 1 } else { 0 })",
            "StressFrames=$Stress", "Build=$build")
        if ($Rounds -gt 0) { $debugIni += "Rounds=$Rounds" }
        if ($Capture) {
            $debugIni += "AutoCapture=1"
            $debugIni += "CaptureProvider=$(if ($CaptureProvider -eq 'FSR31') { 256 } else { 257 })"  # EDPE_DEBUG_PROVIDER_FSR31=0x100 FSR4=0x101
        }
        # [Test] Dred lives in edpe.ini (read by the host hook); capture-deploys force 1 so a
        # device removal during an FG capture leaves breadcrumbs in edpe.log. -ModuleOnly leaves
        # it unchanged: the existing value stays.
        if ($ModuleOnly) { $dredWritten = 'unchanged' } elseif ($Capture) { Set-IniValue $ini 'Test' 'Dred' 1 } else { Set-IniValue $ini 'Test' 'Dred' 0 }
        if ($CaptureSequence) { $debugIni += "CaptureSequence=$CaptureSequence" }
        if ($PresentMonPath) { $debugIni += "PresentMonPath=$PresentMonPath" }
        $debugIni += $DebugKey
        Set-Content (Join-Path $game 'edpe_debug.ini') $debugIni -Encoding ascii
    } else {
        # Clean release: remove any module and config a previous dev deploy left behind.
        Remove-Item (Join-Path $game 'edpe_debug.dll'), (Join-Path $game 'edpe_debug.ini') -Force -ErrorAction SilentlyContinue
    }

    $devWritten = if ($NoDev) { 0 } elseif ($ModuleOnly) { 'unchanged' } else { 1 }
    $dredWritten = if ($ModuleOnly) { 'unchanged' } elseif ($Capture) { 1 } else { 0 }  # NoDev never reaches here: -NoDev rejects -ModuleOnly/-Capture up front; writes live in the -not $NoDev block above
    "Deployed $build to $game$(if ($ModuleOnly) { ' (module only: edpe.ini untouched)' })$(if ($NoDev) { ' (clean release: no debug module, DEV=0)' })"
    if (-not $NoDev) {
        "DEV=$devWritten Dred=$dredWritten Backend=$Backend Mode=$Mode Sharpness=$($Sharpness.ToString('0.00', $inv)) AutoRun=$([int]$AutoRun.IsPresent) AutoExit=$([int]$AutoExit.IsPresent)"
        'Start the game and load a static scene. Menu: F5, then "EDPE Developer Tests". Then run: edpe-test.ps1 Collect'
    } else {
        'Start the game normally. No test module is deployed.'
    }
}

# ---------------------------------------------------------------- collect

# Machine state recorded beside the results, so a change in the environment can be told apart from a code change.
# For each capture, the share of frames PresentMon never displayed in the first (frame generation off) phase is a
# health check: a healthy windowed session displays nearly every frame there, a degraded window state does not.
function Write-Environment([string]$dest, [string]$game) {
    $lines = @("collected: $(Get-Date -Format s)")
    try {
        $os = Get-CimInstance Win32_OperatingSystem
        $lines += "windows: $($os.Caption) $($os.Version)"
        foreach ($gpu in Get-CimInstance Win32_VideoController) {
            $lines += "gpu: $($gpu.Name) driver=$($gpu.DriverVersion) refresh=$($gpu.CurrentRefreshRate)Hz mode=$($gpu.CurrentHorizontalResolution)x$($gpu.CurrentVerticalResolution)"
        }
    } catch { $lines += "system query failed: $($_.Exception.Message)" }
    $overlayNames = 'RTSS', 'MSIAfterburner', 'Discord', 'obs64', 'GameBar', 'gameoverlayui', 'NVIDIA Share', 'RadeonSoftware', 'AMDRSServ'
    $running = @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $overlayNames -contains $_.ProcessName } |
        Select-Object -ExpandProperty ProcessName -Unique)
    $lines += "overlay processes: $(if ($running) { $running -join ', ' } else { 'none found' })"
    $reshade = @('dxgi.log', 'ReShade.ini', 'reshade-shaders') | Where-Object { Test-Path (Join-Path $game $_) }
    $lines += "reshade files in game folder: $(if ($reshade) { $reshade -join ', ' } else { 'none' })"

    foreach ($cap in Get-ChildItem $dest -Directory -Filter 'edpe-capture-*') {
        $events = Join-Path $cap.FullName 'events.csv'
        $pm = Join-Path $cap.FullName 'presentmon.csv'
        if (-not ((Test-Path $events) -and (Test-Path $pm))) { continue }
        # -as [double] instead of a cast: a malformed or empty cell yields $null and the row is
        # filtered out, where [double] would throw and kill Collect (r10 :486).
        $starts = @(Import-Csv $events | Where-Object { $_.event -eq 'phase_start' } | ForEach-Object { $_.qpc_ms -as [double] } | Where-Object { $null -ne $_ })
        if ($starts.Count -lt 2) { continue }
        $rows = @(Import-Csv $pm | Where-Object { $t = $_.CPUStartQPCTime -as [double]; $null -ne $t -and $t -ge $starts[0] -and $t -lt $starts[1] })
        if ($rows.Count -eq 0) { continue }
        $never = 100.0 * @($rows | Where-Object { $_.DisplayedTime -eq 'NA' }).Count / $rows.Count
        $flag = if ($never -gt 5) { 'DEGRADED (over 5%)' } else { 'ok' }
        $lines += ("capture {0}: first phase never displayed {1:0.0}% of {2} frames, {3}" -f $cap.Name, $never, $rows.Count, $flag)
    }
    Set-Content (Join-Path $dest 'environment.txt') $lines -Encoding ascii
    $lines | Where-Object { $_ -like 'capture *' -or $_ -like 'overlay*' } | ForEach-Object { $_ }
}

function Invoke-Collect([string]$game) {
    Assert-GameDir $game
    $out = if ($OutDir) { $OutDir } else { Join-Path (Get-Location).Path 'edpe-test-results' }
    New-Item -ItemType Directory -Force $out | Out-Null
    $indexPath = Join-Path $out 'collected.txt'
    $known = if (Test-Path $indexPath) { @(Get-Content $indexPath) } else { @() }

    $new = @(Get-ChildItem $game -Filter 'edpe-selftest-*' -File) + @(Get-ChildItem $game -Filter 'edpe-capture-*' -Directory)

    # Build id first: it dedupes the index AND names the destination folder, one value.
    $buildId = 'unknown'
    $dbgIni = Join-Path $game 'edpe_debug.ini'
    if (Test-Path $dbgIni) { $m = Select-String -Path $dbgIni -Pattern '^Build=(.+)$' | Select-Object -First 1; if ($m) { $buildId = $m.Matches[0].Groups[1].Value.Trim() } }
    # Pair key '<name> <buildId>' (plan #6): the same capture name under a NEW build is new
    # data and must collect again; legacy bare-name lines = empty buildId, so they never
    # suppress a new build's folder. Names come from the game dir and cannot collide with
    # pair lines (edpe-selftest-*/edpe-capture-* filters), so plain name compare stays valid.
    $new = @($new | Where-Object { ($known -notcontains $_.Name) -and ($known -notcontains "$($_.Name) $buildId") })
    if ($new.Count -eq 0) { 'No new self-test reports or capture folders in the game folder.'; return }

    # Completeness: a capture folder without presentmon.csv is half-written (PresentMon still
    # open, or interrupted). Skip it this run, do not record it: the next Collect sees it again
    # once the csv exists. Self-test json files are complete when present.
    $complete = @($new | Where-Object {
        -not $_.PSIsContainer -or (Test-Path (Join-Path $_.FullName 'presentmon.csv'))
    })
    if (-not $complete.Count) {
        "Capture folders found but presentmon.csv not written yet: $($new.Name -join ', ') — collect again once PresentMon finishes."
        return
    }

    $label = ($buildId -replace '[^\w.@-]', '_')
    $dest = Join-Path $out "$(Get-Date -Format 'yyyyMMdd-HHmmss')-$label"
    New-Item -ItemType Directory -Force $dest | Out-Null
    foreach ($item in $complete) { Copy-Item $item.FullName $dest -Recurse -Force }
    foreach ($f in 'edpe.log', 'edpe.ini', 'edpe_debug.ini') {
        if (Test-Path (Join-Path $game $f)) { Copy-Item (Join-Path $game $f) $dest -Force }
    }
    Add-Content $indexPath ($complete | ForEach-Object { "$($_.Name) $buildId" })
    "Collected $($complete.Count) item(s) into $dest"
    Write-Environment $dest $game

    # One row per option from each self-test JSON: frame time is present to present inside the process.
    $rows = @()
    foreach ($j in Get-ChildItem $dest -Filter 'edpe-selftest-*.json' -File) {
        # try/catch per file: a self-test JSON truncated by a crash mid-write must warn and skip,
        # not abort the whole Collect (r10 :526). -ErrorAction Stop makes ConvertFrom-Json throw.
        $d = $null
        try { $d = Get-Content $j.FullName -Raw | ConvertFrom-Json } catch { "self-test JSON unreadable, skipped: $($j.Name) ($($_.Exception.Message))" | Write-Host; continue }
        if (-not $d.summary) { continue }
        foreach ($s in $d.summary) {
            $rows += [pscustomobject]@{
                report = $j.Name; build = $d.build; scene = $Scene; mode = $d.mode; sharpness = ('{0:0.00}' -f $d.sharpness)
                option = $s.option; blocks = $s.blocks; median_ms = ('{0:0.00}' -f $s.meanMedianMs); p99_ms = ('{0:0.00}' -f $s.meanP99Ms)
                spread_ms = ('{0:0.00}' -f ($s.maxMedianMs - $s.minMedianMs)); gpu_timer_ms = ('{0:0.00}' -f $s.meanGpuMs)
            }
        }
    }
    if ($rows.Count -gt 0) {
        $rows | Export-Csv (Join-Path $dest 'summary.csv') -NoTypeInformation -Encoding ascii
        $rows | Format-Table option, blocks, median_ms, p99_ms, spread_ms, gpu_timer_ms -AutoSize | Out-String | Write-Host
    }

    # Present-mode timeline: per-phase present path, unshown share and the flip<->copy transition
    # that marks FG-teardown judder. Written to environment.txt so a capture is self-diagnosing for
    # the present-mode regression without opening PresentMon. Needs python; skipped silently otherwise.
    $timeline = Join-Path $PSScriptRoot 'present_mode_timeline.py'
    if ((Test-Path $timeline) -and (Get-Command python -ErrorAction SilentlyContinue)) {
        # Assign before the loop: the failure branch below writes environment.txt too.
        $envFile = Join-Path $dest 'environment.txt'
        foreach ($cap in Get-ChildItem $dest -Filter 'edpe-capture-*' -Directory) {
            "--- present-mode timeline: $($cap.Name)"
            $tl = & python -I $timeline $cap.FullName 2>&1
            if ($LASTEXITCODE -ne 0) {
                # A failed timeline must not masquerade as a table: record the failure, keep the
                # output for debugging, but label it so environment.txt is honest about its source.
                "timeline failed (exit $LASTEXITCODE): $($cap.Name)" | Write-Host
                Add-Content $envFile ''
                Add-Content $envFile "present-mode timeline: $($cap.Name) FAILED (exit $LASTEXITCODE)"
                $tl | ForEach-Object { Add-Content $envFile "  $_" }
                continue
            }
            $tl | Write-Host
            Add-Content $envFile ''
            Add-Content $envFile "present-mode timeline: $($cap.Name)"
            $tl | ForEach-Object { Add-Content $envFile $_ }
        }
    }

    foreach ($t in Get-ChildItem $dest -Filter 'edpe-selftest-*.txt' -File) { "--- $($t.Name)"; Get-Content $t.FullName | Select-Object -First 40 }
}

# ---------------------------------------------------------------- restore

function Invoke-Restore([string]$game) {
    Assert-GameDir $game
    Assert-GameClosed
    $backupRoot = Join-Path $work 'game-backup'
    $marker = Join-Path $backupRoot 'LATEST.txt'
    if (-not (Test-Path $marker)) { 'Nothing to restore: no test build was deployed from this work folder.'; return }
    $backup = Join-Path $backupRoot ((Get-Content $marker -Raw).Trim())
    if (-not (Test-Path $backup)) { throw "Backup folder missing: $backup. Not removing anything." }

    # Capture folders (edpe-capture-* beside dxgi.dll, written by the module's scripted capture)
    # are evidence, not managed files: Restore must never delete an uncollected one. Move them to
    # <WorkDir>\uncollected\ and report, so a Restore before Collect loses nothing.
    $uncollected = Join-Path $work 'uncollected'
    $moved = @()
    foreach ($cap in @(Get-ChildItem $game -Directory -Filter 'edpe-capture-*')) {
        if (-not (Test-Path $uncollected)) { New-Item -ItemType Directory -Force $uncollected | Out-Null }
        $target = Join-Path $uncollected $cap.Name
        if (Test-Path $target) { throw "Capture folder already staged in $uncollected`: $($cap.Name). Move or Collect it by hand first." }
        Move-Item $cap.FullName $uncollected
        $moved += $cap.Name
    }
    if ($moved.Count) { "Moved uncollected capture folders to $uncollected`: $($moved -join ', ')" }

    foreach ($f in $managedFiles) { $p = Join-Path $game $f; if (Test-Path $p) { Remove-Item $p -Force } }
    $d3d12 = Join-Path $game 'D3D12'
    if (Test-Path (Join-Path $d3d12 'D3D12Core.dll')) { Remove-Item (Join-Path $d3d12 'D3D12Core.dll') -Force }
    if ((Test-Path $d3d12) -and -not (Get-ChildItem $d3d12 -Force)) { Remove-Item $d3d12 -Force }

    foreach ($f in $managedFiles) { $b = Join-Path $backup $f; if (Test-Path $b) { Copy-Item $b $game -Force } }
    if (Test-Path (Join-Path $backup 'D3D12')) { Copy-Item (Join-Path $backup 'D3D12') $game -Recurse -Force }
    Remove-Item $marker -Force
    "Removed the test build and restored the originals from $backup (edpe.log and reports in the game folder were left in place)."
}

# ---------------------------------------------------------------- status

function Show-Status([string]$repo, [string]$game) {
    "RepoDir : $repo"
    "WorkDir : $work"
    "GameDir : $(if ($game) { $game } else { '(not found: pass -GameDir or set EDPE_GAME_DIR)' })"
    if ($game -and (Test-Path (Join-Path $game 'EliteDangerous64.exe'))) {
        "Game    : $(if (Get-Process EliteDangerous64 -ErrorAction SilentlyContinue) { 'running' } else { 'closed' })"
        $deployed = Test-Path (Join-Path $game 'edpe_debug.dll')
        $b = ''
        if ($deployed -and (Test-Path (Join-Path $game 'edpe_debug.ini'))) { $m = Select-String -Path (Join-Path $game 'edpe_debug.ini') -Pattern '^Build=(.+)$' | Select-Object -First 1; if ($m) { $b = " ($($m.Matches[0].Groups[1].Value.Trim()))" } }
        "Deployed: $(if ($deployed) { "test build$b" } else { 'no' })"
        # Module presence and liveness (owner decision 2026-12-11): hashes of the
        # deployed binaries, and the newest completed report as the handshake proof -
        # a completed report only exists if the module loaded and talked to the host.
        # Completion proof: a self-test .json pairs with its .txt (the .txt closes last);
        # a capture folder needs its summary.txt. A completed report proves the handshake
        # regardless of age; age alone is a soft note, never a hard STALE verdict.
        foreach ($f in 'dxgi.dll', 'edpe_debug.dll') {
            $p = Join-Path $game $f
            if (Test-Path $p) {
                $h = (Get-FileHash -Algorithm MD5 $p).Hash.ToLower()
                "$($f.PadRight(16)): $h ($([int]((Get-Item $p).Length / 1kb)) KB)"
            } else {
                "$($f.PadRight(16)): not deployed"
            }
        }
        $report = @(Get-ChildItem $game -Filter 'edpe-selftest-*.json' -File -EA SilentlyContinue | Where-Object { Test-Path ($_.FullName -replace '\.json$', '.txt') }) + @(Get-ChildItem $game -Filter 'edpe-capture-*' -Directory -EA SilentlyContinue | Where-Object { Test-Path (Join-Path $_.FullName 'summary.txt') }) | Sort-Object LastWriteTime -Descending | Select-Object -First 1
        $running = Get-Process EliteDangerous64 -ErrorAction SilentlyContinue
        if ($report) {
            $ageMin = [math]::Round(((Get-Date) - $report.LastWriteTime).TotalMinutes, 1)
            "Last report : $($report.Name) ($ageMin min ago)"
            if ($running -and $ageMin -gt 10) { 'Handshake   : module answered (completed report on disk); none this session yet - check edpe.log for "EDPE debug: edpe_debug.dll loaded (developer test build)"' }
            elseif ($running) { 'Handshake   : live (module reported this session)' }
        } else {
            "Last report : none$(if ($running) { ' - no report yet: module not initialized, or deployed with AutoRun=0 and nothing triggered (check edpe.log)' })"
        }
    }
    $builds = Join-Path $work 'builds'
    if (Test-Path $builds) { "Builds  : $((Get-ChildItem $builds -Directory | ForEach-Object { $_.Name }) -join ', ')" } else { 'Builds  : none' }
    foreach ($tool in 'git', 'cmake', 'python') { "$($tool.PadRight(8)): $(if (Get-Command $tool -ErrorAction SilentlyContinue) { 'found' } else { 'missing' })" }
}

# ---------------------------------------------------------------- main

$repoPath = Resolve-RepoDir
$work = if ($WorkDir) { $WorkDir } elseif ($env:EDPE_TEST_DIR) { $env:EDPE_TEST_DIR } else { Join-Path $env:LOCALAPPDATA 'edpe-test' }
if ($Capture -and $AutoRun) { throw '-Capture and -AutoRun both start at StartDelay; pick one.' }
if ($NoDev) {
    foreach ($m in @('ModuleOnly', 'AutoRun', 'Capture', 'DebugKey')) {
        $bad = if ($m -eq 'DebugKey') { [bool]$DebugKey } else { (Get-Variable $m).Value }
        if ($bad) { throw "-NoDev is a clean release deploy and cannot be combined with -$m." }
    }
}
$gamePath = Find-GameDir

switch ($Command) {
    'Status'  { Show-Status $repoPath $gamePath }
    'Build'   { Invoke-Build $repoPath (Resolve-Sha $repoPath $Ref) }
    'Deploy'  { Invoke-Deploy $repoPath (Resolve-Sha $repoPath $Ref) $gamePath }
    'Collect' { Invoke-Collect $gamePath }
    'Restore' { Invoke-Restore $gamePath }
}
