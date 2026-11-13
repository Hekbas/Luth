# Image parity of two builds on the same scenes: is this checkout's raster image the one the base build draws?
#
#   .\parity_ab.ps1 -Base <root of the base checkout> -Project <x.luthproj> -Scenes Sponza,Bistro
#   .\parity_ab.ps1 -Project <x.luthproj> -Scenes Bistro -BaseRuns 4    # no -Base: is this build repeatable?
#
# Every capture is a float .pfm. An RGBE .hdr base quantizes each channel to 8 bits against its pixel's brightest one, an
# error of up to 5e-2 relMSE on Sponza that hides any real difference under it. The base build runs -BaseRuns times: the
# spread of its own images is the noise floor. About 1 Bistro run in 20 starts from other ray results on identical inputs
# (see capture-harness.md "Repeatability"), so each new run is scored against the base run it is closest to, and the
# build differs only if every new run does. A build where some runs differ is named, not hidden: an intermittent fault
# looks like that too. Exit 0 equal or within the floor, 1 differs, 3 void.

param(
    [string]   $Base     = "",
    [string]   $New      = "",
    [Parameter(Mandatory)] [string] $Project,
    [string[]] $Scenes   = @('Sponza', 'Bistro'),
    [int]      $BaseRuns = 2,
    [int]      $NewRuns  = 2,
    [int]      $Width    = 1280,
    [int]      $Height   = 720,
    [int]      $Frames   = 48,
    [string]   $Config   = 'Release',
    [string]   $Out      = 'parity_ab',
    [string[]] $Extra    = @('--set', 'renderMode=0'),
    [switch]   $NoGpuLock   # test_gates.py: its stub renders nothing
)

$ErrorActionPreference = 'Stop'
# Depth ties and half-float rounding: 1-3 pixels after 48 frames, relMSE up to 4e-7 after 120 (Bistro, 14 runs).
$noise = 1e-6
$Scenes = @($Scenes | ForEach-Object { $_ -split ',' })
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if (-not $New) { $New = $repo }
$hdrStats = Join-Path $PSScriptRoot 'hdr_stats.py'
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$Project = (Resolve-Path $Project).Path

function Shot([string] $root, [string] $scene, [string] $tag) {
    while (-not $NoGpuLock -and @(Get-Process LuthShot, Luthien -ErrorAction SilentlyContinue).Count -gt 0) { Start-Sleep -Seconds 2 }
    $f = "$Out\$scene.$tag.pfm"
    Remove-Item $f -ErrorAction SilentlyContinue
    $argv = @("`"$Project`"", '--scene', "`"$(Join-Path (Split-Path -Parent $Project) "assets\scenes\$scene.luth")`"", '--width', "$Width",
              '--height', "$Height", '--frames', "$Frames", '--wind', 'off', '--hdr', "`"$f`"") + $Extra
    $p = Start-Process (Join-Path $root "bin\windows-x86_64\$Config\LuthShot\LuthShot.exe") -ArgumentList $argv -WorkingDirectory $root `
        -PassThru -Wait -WindowStyle Hidden -RedirectStandardOutput "$Out\$scene.$tag.log" -RedirectStandardError "$Out\$scene.$tag.err"
    $ok = (Test-Path $f) -and $p.ExitCode -in 0, 2   # 2 = errors logged; the frame is still valid
    return [pscustomobject]@{ Tag = $tag; File = $f; Exit = $p.ExitCode; Ok = $ok }
}
function Compare-To([string] $test, [string] $ref) { return (& python $hdrStats --compare $test $ref) | ConvertFrom-Json }

# Sessions sharing this machine serialize GPU work through one lock file (see bench_ab.ps1).
$main = git -C $repo rev-parse --path-format=absolute --git-common-dir
$lock = Join-Path (Split-Path -Parent $main) '.claude\gpu-bench.lock'
for ($i = 0; -not $NoGpuLock; $i++) {
    try { $fs = [System.IO.File]::Open($lock, 'CreateNew', 'Write'); $fs.Close(); break }
    catch { if ($i -ge 720) { throw "GPU lock $lock held for an hour" }; Start-Sleep -Seconds 5 }
}
if (-not $NoGpuLock) { Set-Content $lock "parity_ab.ps1 pid $PID" }

$rows = @(); $runs = @{}
try {
    foreach ($s in $Scenes) {
        $runs[$s] = @(1..$BaseRuns | ForEach-Object { Shot $(if ($Base) { $Base } else { $New }) $s "base$_" })
        if ($Base) { $runs[$s] += @(1..$NewRuns | ForEach-Object { Shot $New $s "new$_" }) }
    }
}
finally { if (-not $NoGpuLock) { Remove-Item $lock -ErrorAction SilentlyContinue } }

foreach ($s in $Scenes) {
    $void = @($runs[$s] | Where-Object { -not $_.Ok })
    foreach ($r in $void) { $rows += [pscustomobject]@{ Scene = $s; Run = $r.Tag; DiffPct = $null; RelMSE = $null; LumRatio = $null; Verdict = "VOID(exit $($r.Exit))" } }
    if ($void.Count) { continue }
    $bases = @($runs[$s] | Where-Object { $_.Tag -like 'base*' })
    $floor = $noise
    for ($k = 1; $k -lt $bases.Count; $k++) {
        $c = Compare-To $bases[$k].File $bases[0].File
        $floor = [math]::Max($floor, $c.relMSE)
        $rows += [pscustomobject]@{ Scene = $s; Run = "$($bases[$k].Tag) vs base1"; DiffPct = $c.diffPct; RelMSE = $c.relMSE; LumRatio = $c.lumRatio
                                    Verdict = $(if ($c.diffPct -eq 0) { 'bit-exact' } elseif ($c.relMSE -le $noise) { 'rounding' } else { 'not repeatable' }) }
    }
    if (-not $Base) { continue }
    $off = 0
    foreach ($n in @($runs[$s] | Where-Object { $_.Tag -like 'new*' })) {
        $best = $null
        foreach ($b in $bases) { $c = Compare-To $n.File $b.File; if ($null -eq $best -or $c.relMSE -lt $best.relMSE) { $best = $c } }
        $v = if ($best.diffPct -eq 0) { 'bit-exact' } elseif ($best.relMSE -le $floor) { 'within the floor' } else { $off++; 'off' }
        $rows += [pscustomobject]@{ Scene = $s; Run = "$($n.Tag) vs closest base"; DiffPct = $best.diffPct; RelMSE = $best.relMSE; LumRatio = $best.lumRatio; Verdict = $v }
    }
    $rows += [pscustomobject]@{ Scene = $s; Run = 'build'; DiffPct = $null; RelMSE = $null; LumRatio = $null
                                Verdict = $(if ($off -eq $NewRuns) { 'DIFFERS' } elseif ($off) { "equal, but $off of $NewRuns runs off: repeat with more -NewRuns" } else { 'equal' }) }
}
$rows | Format-Table -AutoSize | Out-String -Width 200 | Write-Host
ConvertTo-Json @($rows) -Depth 3 | Set-Content "$Out\parity_ab.json"
if (@($rows | Where-Object { $_.Verdict -like 'VOID*' }).Count) { exit 3 }
if (@($rows | Where-Object { $_.Verdict -in 'DIFFERS', $(if (-not $Base) { 'not repeatable' }) }).Count) { exit 1 }
exit 0
