# Interleaved A/B frame benchmark: one reference build (e.g. the previous release) against this checkout, several
# configurations, repeated, each run on an idle GPU. Another LuthShot or Luthien on the machine competes for the GPU
# and voids a run (memory: measurement discipline), so the runner waits for the GPU to be free before each run and
# discards a run that saw a foreign process start while it ran.
#
#   .\bench_ab.ps1 -RefExe <old LuthShot.exe> -RefRoot <old engine root> -RefProject <copy of the project for the
#                  old build> -Project <project for this build> -Scenes Sponza,Bistro -Repeats 3
#
# Each build gets its own project copy: a model artifact version bump makes the two builds re-import each other's
# library forever. Writes bench_ab.json + a table: wall, GPU span, raster geometry ms, draws and triangles.

param(
    [Parameter(Mandatory)] [string] $RefExe,
    [Parameter(Mandatory)] [string] $RefRoot,
    [Parameter(Mandatory)] [string] $RefProject,
    [Parameter(Mandatory)] [string] $Project,
    [string[]] $Scenes  = @('Sponza', 'Bistro'),
    [int]      $Repeats = 3,
    [int]      $Frames  = 200,
    [int]      $Width   = 1920,
    [int]      $Height  = 1080,
    [string]   $Config  = 'Release',
    [string]   $Out     = 'bench_ab'
)

$ErrorActionPreference = 'Stop'
$Scenes = @($Scenes | ForEach-Object { $_ -split ',' })
$repo   = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$newExe = Join-Path $repo "bin\windows-x86_64\$Config\LuthShot\LuthShot.exe"
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path

# Configurations of this build; 'ref' is the reference build at its defaults.
$configs = @(
    @{ Tag = 'ref';     Ref = $true;  Set = @() },
    @{ Tag = 'new';     Ref = $false; Set = @() },
    @{ Tag = 'nolod';   Ref = $false; Set = @('geometry.lod=false') },
    @{ Tag = 'noocc';   Ref = $false; Set = @('geometry.occlusion=false') },
    @{ Tag = 'legacy';  Ref = $false; Set = @('geometry.gpuDriven=false', 'geometry.lod=false') },
    # Forward+ vs deferred: the forward pass with an unlit fragment is its raster + material-fetch share.
    @{ Tag = 'unlit';   Ref = $false; Set = @(); Args = @('--shade', '1') }
)

function Foreign-Gpu([int[]] $mine) {
    @(Get-Process LuthShot, Luthien -ErrorAction SilentlyContinue | Where-Object { $mine -notcontains $_.Id })
}

function Wait-Idle {
    for ($i = 0; $i -lt 720; $i++) {   # up to an hour
        if ((Foreign-Gpu @()).Count -eq 0) { return }
        Start-Sleep -Seconds 5
    }
    throw 'GPU never became idle'
}

function Run-Bench($cfg, [string] $scene, [string] $json, [bool] $stats) {
    $proj = if ($cfg.Ref) { $RefProject } else { $Project }
    $scenePath = Join-Path (Join-Path (Split-Path -Parent $proj) 'assets\scenes') "$scene.luth"
    $argv = @($proj, '--scene', $scenePath, '--bench', $json, '--bench-frames', "$Frames", '--width', "$Width",
              '--height', "$Height", '--wind', 'off', '--set', 'renderMode=0')
    if ($stats -and -not $cfg.Ref) { $argv += '--bench-stats' }
    foreach ($kv in $cfg.Set) { $argv += @('--set', $kv) }
    if ($cfg.Args) { $argv += $cfg.Args }
    $exe = if ($cfg.Ref) { $RefExe } else { $newExe }
    $wd  = if ($cfg.Ref) { $RefRoot } else { $repo }
    for ($attempt = 0; $attempt -lt 8; $attempt++) {
        Wait-Idle
        $p = Start-Process $exe -ArgumentList $argv -WorkingDirectory $wd -PassThru -WindowStyle Hidden
        $contaminated = $false
        while (-not $p.HasExited) {
            if ((Foreign-Gpu @($p.Id)).Count -gt 0) { $contaminated = $true }
            Start-Sleep -Milliseconds 500
        }
        if (-not $contaminated -and (Test-Path $json)) { return $p.ExitCode }
        Write-Host "  run contaminated or failed, retrying: $json"
        Remove-Item $json -ErrorAction SilentlyContinue
    }
    return -1
}

# Sessions sharing this machine serialize benchmarks through one lock file (created exclusively, deleted after).
$lock = Join-Path $repo '.claude\gpu-bench.lock'
$main = git -C $repo rev-parse --path-format=absolute --git-common-dir 2>$null
if ($main) { $lock = Join-Path (Split-Path -Parent $main) '.claude\gpu-bench.lock' }
$ownLock = $false
for ($i = 0; -not $ownLock; $i++) {
    try { $fs = [System.IO.File]::Open($lock, 'CreateNew', 'Write'); $fs.Close(); $ownLock = $true }
    catch {
        if ($i -ge 720) { throw "bench lock $lock held for an hour" }
        Start-Sleep -Seconds 5
    }
}
Set-Content $lock "bench_ab.ps1 pid $PID"

$results = New-Object System.Collections.ArrayList
try {
foreach ($scene in $Scenes) {
    # Warm both builds' caches (shader compile, PSO, imports) outside the measurement.
    foreach ($cfg in $configs) { if ($cfg.Tag -in 'ref', 'new') { [void](Run-Bench $cfg $scene "$Out\warm.$scene.$($cfg.Tag).json" $false) } }
    for ($r = 1; $r -le $Repeats; $r++) {
        foreach ($cfg in $configs) {
            $json = "$Out\$scene.$($cfg.Tag).$r.json"
            $code = Run-Bench $cfg $scene $json $false
            if (-not (Test-Path $json)) { Write-Host "  no result after retries, skipped: $json"; continue }
            $d = Get-Content $json -Raw | ConvertFrom-Json
            $pass = @{}
            foreach ($p in $d.passes) { $pass[$p.name] = $p.meanMs + ($(if ($pass.ContainsKey($p.name)) { $pass[$p.name] } else { 0 })) }
            $geo = 0.0
            foreach ($k in 'DepthPrepass', 'DepthPrepassEarly', 'DepthPrepassLate', 'HzbBuild', 'CullEarly', 'CullLate',
                           'SlimGBufferPass', 'GeometryPass', 'FrustumCull.Cam') { if ($pass.ContainsKey($k)) { $geo += $pass[$k] } }
            [void]$results.Add([pscustomobject]@{
                Scene = $scene; Config = $cfg.Tag; Rep = $r; Exit = $code
                WallMs = [math]::Round($d.frames.wallMs.mean, 2); GpuSpanMs = [math]::Round($d.frames.gpuSpanMs.mean, 2)
                RasterGeoMs = [math]::Round($geo, 3)
                ForwardMs = [math]::Round($(if ($pass.ContainsKey('GeometryPass')) { $pass['GeometryPass'] } else { 0 }), 3)
                SlimMs = [math]::Round($(if ($pass.ContainsKey('SlimGBufferPass')) { $pass['SlimGBufferPass'] } else { 0 }), 3)
                TlasMs = [math]::Round($(if ($pass.ContainsKey('TlasBuild')) { $pass['TlasBuild'] } else { 0 }), 3)
                PsoRestarts = $d.frames.psoRestarts
            })
        }
    }
    # One stats run per configuration of this build: primitives submitted and draws the cull kept.
    foreach ($cfg in $configs | Where-Object { -not $_.Ref }) {
        $json = "$Out\$scene.$($cfg.Tag).stats.json"
        [void](Run-Bench $cfg $scene $json $true)
        if (-not (Test-Path $json)) { Write-Host "  no stats result, skipped: $json"; continue }
        $d = Get-Content $json -Raw | ConvertFrom-Json
        [void]$results.Add([pscustomobject]@{
            Scene = $scene; Config = "$($cfg.Tag)-stats"; Rep = 0; Exit = 0
            IaPrimitives = [math]::Round($d.geometry.iaPrimitives.mean, 0); CullItems = [math]::Round($d.geometry.cullItems.mean, 0)
            MainDraws = [math]::Round($d.geometry.cullMainDraws.mean, 0); MainTriangles = [math]::Round($d.geometry.cullMainTriangles.mean, 0)
            VramMB = [math]::Round($d.vram.deviceLocalUsageMB, 0); BlasMB = [math]::Round($d.vram.classAccelStructureMB, 0)
        })
    }
}
}
finally { Remove-Item $lock -ErrorAction SilentlyContinue }

$results | ConvertTo-Json -Depth 3 | Set-Content "$Out\bench_ab.json"
$results | Format-Table -AutoSize | Out-String -Width 240 | Write-Host
