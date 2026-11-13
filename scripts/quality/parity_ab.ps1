# Image parity of two builds on the same scenes: is this checkout's raster image the one the base build draws?
#
#   .\parity_ab.ps1 -Base <root of the base checkout> -Project <x.luthproj> -Scenes Sponza,Bistro
#   .\parity_ab.ps1 -Project <x.luthproj> -Scenes Bistro -BaseRuns 4    # no -Base: is this build repeatable?
#
# Every capture is a float .pfm. An RGBE .hdr base quantizes each channel to 8 bits against its pixel's brightest one, an
# error of up to 5e-2 relMSE on Sponza that hides any real difference under it. The base build runs -BaseRuns times: the
# spread of its own images is the noise floor, and the new image is scored against the base run it is closest to, so a
# base that lands in one of two states is not reported as a difference. Exit 0 equal or within the floor, 1 differs, 3 void.

param(
    [string]   $Base     = "",
    [string]   $New      = "",
    [Parameter(Mandatory)] [string] $Project,
    [string[]] $Scenes   = @('Sponza', 'Bistro'),
    [int]      $BaseRuns = 2,
    [int]      $Width    = 1280,
    [int]      $Height   = 720,
    [int]      $Frames   = 48,
    [string]   $Config   = 'Release',
    [string]   $Out      = 'parity_ab',
    [string[]] $Extra    = @('--set', 'renderMode=0')
)

$ErrorActionPreference = 'Stop'
$Scenes = @($Scenes | ForEach-Object { $_ -split ',' })
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if (-not $New) { $New = $repo }
$hdrStats = Join-Path $PSScriptRoot 'hdr_stats.py'
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$Project = (Resolve-Path $Project).Path

function Shot([string] $root, [string] $scene, [string] $tag) {
    while (@(Get-Process LuthShot, Luthien -ErrorAction SilentlyContinue).Count -gt 0) { Start-Sleep -Seconds 2 }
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
for ($i = 0; ; $i++) {
    try { $fs = [System.IO.File]::Open($lock, 'CreateNew', 'Write'); $fs.Close(); break }
    catch { if ($i -ge 720) { throw "GPU lock $lock held for an hour" }; Start-Sleep -Seconds 5 }
}
Set-Content $lock "parity_ab.ps1 pid $PID"

$rows = @(); $runs = @{}
try {
    foreach ($s in $Scenes) {
        $runs[$s] = @(1..$BaseRuns | ForEach-Object { Shot $(if ($Base) { $Base } else { $New }) $s "base$_" })
        if ($Base) { $runs[$s] += Shot $New $s 'new' }
    }
}
finally { Remove-Item $lock -ErrorAction SilentlyContinue }

foreach ($s in $Scenes) {
    $void = @($runs[$s] | Where-Object { -not $_.Ok })
    foreach ($r in $void) { $rows += [pscustomobject]@{ Scene = $s; Run = $r.Tag; DiffPct = $null; RelMSE = $null; LumRatio = $null; Verdict = "VOID(exit $($r.Exit))" } }
    if ($void.Count) { continue }
    $bases = @($runs[$s] | Where-Object { $_.Tag -ne 'new' })
    $floor = 0.0; $floorPct = 0.0
    for ($k = 1; $k -lt $bases.Count; $k++) {
        $c = Compare-To $bases[$k].File $bases[0].File
        $floor = [math]::Max($floor, $c.relMSE); $floorPct = [math]::Max($floorPct, $c.diffPct)
        $rows += [pscustomobject]@{ Scene = $s; Run = "$($bases[$k].Tag) vs base1"; DiffPct = $c.diffPct; RelMSE = $c.relMSE; LumRatio = $c.lumRatio
                                    Verdict = $(if ($c.diffPct -eq 0) { 'bit-exact' } else { 'not repeatable' }) }
    }
    if (-not $Base) { continue }
    $n = $runs[$s][-1]; $best = $null
    foreach ($b in $bases) { $c = Compare-To $n.File $b.File; if ($null -eq $best -or $c.relMSE -lt $best.relMSE) { $best = $c } }
    $v = if ($best.diffPct -eq 0) { 'bit-exact' } elseif ($best.relMSE -le $floor -and $best.diffPct -le $floorPct) { 'within the floor' } else { 'DIFFERS' }
    $rows += [pscustomobject]@{ Scene = $s; Run = 'new vs closest base'; DiffPct = $best.diffPct; RelMSE = $best.relMSE; LumRatio = $best.lumRatio; Verdict = $v }
}
$rows | Format-Table -AutoSize | Out-String -Width 200 | Write-Host
ConvertTo-Json @($rows) -Depth 3 | Set-Content "$Out\parity_ab.json"
if (@($rows | Where-Object { $_.Verdict -like 'VOID*' }).Count) { exit 3 }
if (@($rows | Where-Object { $_.Verdict -in 'DIFFERS', $(if (-not $Base) { 'not repeatable' }) }).Count) { exit 1 }
exit 0
