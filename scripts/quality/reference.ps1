# Baseline suite: scores the renderer against closed-form values and the unbiased path tracer.
#
# Unlike furnace.ps1 (raster vs path tracer AGREEMENT on env-lit planes), every gate here is either a value
# physics dictates or the --reference path tracer (no firefly clamp, Russian-roulette depth), so an error the
# two paths share can no longer cancel. Most absolute gates are EXPECTED to fail today: the failures are the
# targets the later fidelity work closes, recorded so progress is a number rather than an impression.
#
#   .\reference.ps1                          # everything, results in .\reference
#   .\reference.ps1 -Suites fixtures,display # subset: fixtures | display | signal | contracts | denoise | history | fog | glass | area | shadows | exposure | detail | cache | soak | temporal | scenes | geometry | materials | links
#   .\reference.ps1 -Suites soak -Config Release   # GPU-bound soak; opt-in, as are the geometry rows
#   .\reference.ps1 -TestProject <path>      # project holding the reference scenes (Sponza, Dimitrescu, Bistro)
#   .\reference.ps1 -LockAs <name>           # take turns on the GPU with other runs on this machine
#
# Fixtures come from make_reference_fixtures.py. Exit 3 from any run means Vulkan validation errors; that
# run's numbers are void and the suite reports it as such. Exit 5 means the scene names assets that do not exist: the
# raster and the path tracer both draw those surfaces white, so their agreement says nothing.

param(
    [string]   $Project     = "",
    [string]   $TestProject = "",
    [string[]] $Suites      = @('fixtures', 'display', 'signal', 'contracts', 'denoise', 'history', 'fog', 'glass', 'area', 'shadows', 'materials', 'links', 'cache', 'temporal', 'reconstruct', 'exposure', 'detail', 'scenes'),
    [int]      $Spp         = 256,
    [int]      $SceneSpp    = 512,
    [int]      $SceneWidth  = 960,
    [int]      $SceneHeight = 540,
    [string]   $Out         = "reference",
    [string]   $Config      = "Debug",    # LuthShot build to run (Debug carries the validation layer)
    # geometry suite, LOD 0 parity: a previous build (LuthShot.exe + its engine root) and its own copy of the test
    # project (a model artifact bump makes two builds re-import each other's library).
    [string]   $RefExe      = "",
    [string]   $RefRoot     = "",
    [string]   $RefProject  = "",
    # ReSTIR DI estimator rows: independent random streams (harness.seedSalt) averaged per gate. One stream's
    # 64-frame mean scatters ~0.74% (sd, 8 salts on qa_di_lights) around the loop, so a single seed misses the 1%
    # gate for ~1 salt in 4 of an unbiased estimator; 8 seeds put the gate at 3.8 standard errors.
    [int]      $DiSeeds     = 8,
    [int]      $SoakRuns    = 4,
    # Share the GPU with other runs on this machine: hold .claude/gpu-bench.lock under this name while capturing, and
    # hand it over for three minutes every $LockMinutes. Empty = no lock.
    [string]   $LockAs      = "",
    [double]   $LockMinutes = 8.5
)

$ErrorActionPreference = 'Stop'
$Suites = @($Suites | ForEach-Object { $_ -split ',' })   # -File passes 'a,b' as one string
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$exe  = Join-Path $repo "bin\windows-x86_64\$Config\LuthShot\LuthShot.exe"
if (-not (Test-Path $exe)) { throw "LuthShot not built: $exe" }
if ([string]::IsNullOrEmpty($Project)) { $Project = Join-Path $repo 'samples\Samples.luthproj' }
if ([string]::IsNullOrEmpty($TestProject)) {
    # Luth_PROJECTS sits beside the main checkout; a worktree is nested deeper, so walk up until it appears.
    $probe = $repo
    while ($probe -and -not (Test-Path (Join-Path (Split-Path -Parent $probe) 'Luth_PROJECTS'))) { $probe = Split-Path -Parent $probe }
    $TestProject = Join-Path (Split-Path -Parent $(if ($probe) { $probe } else { $repo })) 'Luth_PROJECTS\Test_v3.7.3\Test_v3.7.3.luthproj'
}
$sceneDir = Join-Path $repo 'samples\assets\scenes'
$uniformEnv = Join-Path $PSScriptRoot 'fixtures\qa_uniform_env.hdr'
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$rows = New-Object System.Collections.ArrayList

# GPU lock (-LockAs). The names are long on purpose: the suites below share this scope. A lock this script left behind is
# recognised by its dead pid; any other lock is waited for, as are .claude/worker-pause and a fresh .claude/gpu-next.
$gpuLockSince = $null
$gpuLockDir = if ($LockAs) { Join-Path (Split-Path -Parent (& git -C $repo rev-parse --path-format=absolute --git-common-dir)) '.claude' }
function Unlock-Gpu {
    if (-not $script:gpuLockSince) { return }
    $script:gpuLockSince = $null
    $file = Join-Path $gpuLockDir 'gpu-bench.lock'
    if ((Get-Content $file -Raw -ErrorAction SilentlyContinue) -match "reference\.ps1 pid $PID\b") { Remove-Item $file -ErrorAction SilentlyContinue }
}
function Lock-Gpu {
    if (-not $LockAs) { return }
    if ($script:gpuLockSince) {
        if (((Get-Date) - $script:gpuLockSince).TotalMinutes -lt $LockMinutes) { return }
        Unlock-Gpu
        Start-Sleep -Seconds 180
    }
    $file = Join-Path $gpuLockDir 'gpu-bench.lock'; $next = Join-Path $gpuLockDir 'gpu-next'
    while ($true) {
        $holder = Get-Content $file -Raw -ErrorAction SilentlyContinue
        if ($holder -match 'reference\.ps1 pid (\d+)' -and -not (Get-Process -Id $Matches[1] -ErrorAction SilentlyContinue)) {
            Remove-Item $file -ErrorAction SilentlyContinue
        }
        $turn = Get-Item $next -ErrorAction SilentlyContinue
        $wait = (Test-Path (Join-Path $gpuLockDir 'worker-pause')) -or
                ($turn -and ((Get-Date) - $turn.LastWriteTime).TotalMinutes -lt 30 -and (Get-Content $next -Raw) -notmatch [regex]::Escape($LockAs))
        if (-not $wait) {
            try {
                $stream = [IO.File]::Open($file, 'CreateNew')
                $bytes = [Text.Encoding]::ASCII.GetBytes("$LockAs reference.ps1 pid $PID")
                $stream.Write($bytes, 0, $bytes.Length); $stream.Close()
                $script:gpuLockSince = Get-Date
                return
            } catch [IO.IOException] { }
        }
        Start-Sleep -Milliseconds 700
    }
}
trap { Unlock-Gpu; break }

# LuthShot finds the engine root (and so the shaders it compiles) from its working directory: pin it to this
# checkout, or a capture from another worktree's shell silently measures that worktree's shaders.
# The fixture project's saved render settings are local editor state (git-ignored): the closed forms assume the defaults.
# The test project keeps its own, they are part of what its baselines measure.
function Invoke-Shot([string[]] $argv, [string] $log) {
    if ($argv[0] -eq $Project) { $argv += '--default-settings' }
    Lock-Gpu
    $p = Start-Process $exe -ArgumentList $argv -WorkingDirectory $repo -Wait -PassThru -WindowStyle Hidden `
        -RedirectStandardOutput $log -RedirectStandardError "$log.err"
    return $p.ExitCode
}

function Read-Json([string] $path) {
    if (-not (Test-Path $path)) { return $null }
    return Get-Content $path -Raw | ConvertFrom-Json
}

function Add-Row([string] $suite, [string] $case, [string] $metric, $value, $target, [string] $status, [string] $note = '') {
    [void]$rows.Add([pscustomobject]@{ Suite = $suite; Case = $case; Metric = $metric; Value = $value;
                                       Target = $target; Status = $status; Note = $note })
}

# Raw ReSTIR DI estimator against a loop reference, once per salted seed. Returns the mean meanLumRatio over the
# seeds, their sd and the worst exit code; the last seed's run keeps the metrics file for inspection.
function Invoke-DiSeeds([string[]] $argv, [string] $loop, [string] $stem) {
    $vals = @(); $worst = 0
    for ($s = 0; $s -lt [math]::Max(1, $DiSeeds); $s++) {
        Remove-Item "$stem.est.json" -ErrorAction SilentlyContinue
        $c = Invoke-Shot ($argv + @('--set', "harness.seedSalt=$s", '--sequence', "$stem.seq.json", '--seq-frames', '64',
                                    '--hdr', "$stem.est.pfm", '--compare', $loop, '--metrics', "$stem.est.json")) "$stem.est.s$s.log"
        $worst = [math]::Max($worst, $c)
        $m = Read-Json "$stem.est.json"
        if ($m) { $vals += [double]$m.meanLumRatio }
    }
    if ($vals.Count -eq 0) { return $null }
    $mean = ($vals | Measure-Object -Average).Average
    $sd = if ($vals.Count -gt 1) { [math]::Sqrt((($vals | ForEach-Object { ($_ - $mean) * ($_ - $mean) }) | Measure-Object -Sum).Sum / ($vals.Count - 1)) } else { 0 }
    return [pscustomobject]@{ Mean = $mean; Sd = $sd; N = $vals.Count; Code = $worst; RelMSE = (Read-Json "$stem.est.json").relMSE }
}

# Exit 2 (errors logged) still measured a valid frame; 1 (capture failed), 3 (validation errors), 4 (crash) and 5
# (the scene names missing assets) did not.
function Status-For([int] $exitCode, [bool] $pass) {
    if ($exitCode -eq 3) { return 'VOID(validation)' }
    if ($exitCode -eq 5) { return 'VOID(dead asset links)' }
    if ($exitCode -ne 0 -and $exitCode -ne 2) { return "VOID(exit $exitCode)" }
    $s = if ($pass) { 'PASS' } else { 'FAIL' }
    if ($exitCode -eq 2) { $s += '*' }
    return $s
}

# Suites on the reference-scene project would otherwise skip without a trace when it is not found.
if (-not (Test-Path $TestProject)) {
    foreach ($s in @('geometry', 'soak', 'temporal', 'scenes') | Where-Object { $Suites -contains $_ }) {
        Add-Row $s 'reference-scene project' 'path' $null $TestProject 'VOID(no test project)'
    }
}

$hdrStats = Join-Path $PSScriptRoot 'hdr_stats.py'
# A run that died (device loss, crash) wrote no image: its statistics read NaN, which passes no gate and, unlike a null
# divisor, does not end the script. The exit code marks the row VOID.
function Roi-Lum([string] $file, [string[]] $list) {
    if (-not (Test-Path $file)) {
        $nan = [double]::NaN
        return @($list | ForEach-Object { [pscustomobject]@{ roi = $_; meanLum = $nan; meanRgb = @($nan, $nan, $nan); pixels = $nan } })
    }
    $j = (& python $hdrStats $file @list) | ConvertFrom-Json
    return @($j.rois | ForEach-Object { $_ })
}
function Hdr-Compare([string] $test, [string] $ref) {
    if (-not ((Test-Path $test) -and (Test-Path $ref))) {
        $nan = [double]::NaN
        return [pscustomobject]@{ relMSE = $nan; maxRelErr = $nan; lumRatio = $nan; refMeanLum = $nan }
    }
    return (& python $hdrStats --compare $test $ref) | ConvertFrom-Json
}

# ---- Closed-form fixtures ----
if ($Suites -contains 'fixtures') {
    # Spheres under a uniform white sky. ROI is the sphere disc (make_reference_fixtures.py: 0.425 of height).
    $roi = '0.5,0.5,0.415'
    $spheres = @('metal_r10', 'metal_r30', 'metal_r50', 'metal_r70', 'metal_r100', 'white_r50')
    foreach ($s in $spheres) {
        $name  = "qa_sphere_$s"
        $scene = Join-Path $sceneDir "$name.luth"
        $base  = @($Project, '--scene', $scene, '--width', '320', '--height', '240', '--env', $uniformEnv,
                   '--expect', '1.0', '--roi', $roi)
        foreach ($mode in 'raster', 'pt') {
            $tag  = "$name.$mode"
            $argv = $base + @('--metrics', "$Out\$tag.json", '--hdr', "$Out\$tag.hdr")
            if ($mode -eq 'pt') { $argv += @('--reference', '--frames', '4', '--spp', "$Spp") }
            else                { $argv += @('--frames', '32') }
            $code = Invoke-Shot $argv "$Out\$tag.log"
            $a = (Read-Json "$Out\$tag.json").absolute
            $err = if ($a) { [math]::Round($a.meanRelErr, 4) } else { $null }
            Add-Row 'furnace' $tag 'meanRelErr vs 1.0' $err '+/-0.02' (Status-For $code ($a -and [math]::Abs($a.meanRelErr) -le 0.02))
        }
    }

    # Black dielectric: specular only, no closed form; per-pixel against the unbiased path tracer.
    foreach ($r in 'r10', 'r30', 'r50', 'r70', 'r100') {
        $name  = "qa_sphere_black_$r"
        $scene = Join-Path $sceneDir "$name.luth"
        $base  = @($Project, '--scene', $scene, '--width', '320', '--height', '240', '--env', $uniformEnv, '--roi', $roi)
        $ref   = "$Out\$name.pt.pfm"
        $c1 = Invoke-Shot ($base + @('--reference', '--frames', '4', '--spp', "$Spp", '--hdr', $ref)) "$Out\$name.pt.log"
        $c2 = Invoke-Shot ($base + @('--frames', '32', '--hdr', "$Out\$name.raster.hdr", '--compare', $ref,
                                     '--metrics', "$Out\$name.json")) "$Out\$name.raster.log"
        $m = Read-Json "$Out\$name.json"
        $ratio = if ($m) { [math]::Round($m.meanLumRatio, 4) } else { $null }
        Add-Row 'furnace' $name 'raster/PT lumRatio' $ratio '1+/-0.05' (Status-For ([math]::Max($c1, $c2)) ($m -and [math]::Abs($m.meanLumRatio - 1) -le 0.05)) ("relMSE {0:N4}" -f $m.relMSE)
    }

    # Sealed boxes: emissive walls (Le = 1), sky off. The answer is the series 1 + A + A^2 + ..., with A the
    # walls' real albedo; the stock Lit wall is a rough dielectric, not Lambertian, so A is measured, not
    # assumed equal to a. Depth-limited traces B_n = 1 + A + ... + A^(n-1) + c A^n, where c is the
    # light-sample share MIS gives the last reflection, so A = (B3 - B2) / (B2 - B1) and the expected value is
    # B3 plus the geometric tail. Depth 1 is skipped as a ratio term: camera rays give it a different c.
    # (PowerShell names are case-insensitive: the albedo is $wallA, never $A, which would clobber $a.)
    foreach ($a in 30, 50, 80) {
        $name  = "qa_box_a$a"
        $sceneArgs = @($Project, '--scene', (Join-Path $sceneDir "$name.luth"), '--width', '320', '--height', '240',
                       '--set', 'harness.sky=0')
        $depthMean = @{}
        $cAlb = 0
        foreach ($d in 1, 2, 3) {
            $c = Invoke-Shot ($sceneArgs + @('--expect', '1', '--metrics', "$Out\$name.depth$d.json", '--reference',
                                             '--set', "pathTrace.maxBounces=$d", '--frames', '4', '--spp', "$Spp")) "$Out\$name.depth$d.log"
            $cAlb = [math]::Max($cAlb, $c)
            $jd = Read-Json "$Out\$name.depth$d.json"
            if ($jd -and $jd.absolute) { $depthMean[$d] = 1.0 + $jd.absolute.meanRelErr }
        }
        $haveA = $depthMean.ContainsKey(1) -and $depthMean.ContainsKey(2) -and $depthMean.ContainsKey(3)
        $wallA = if ($haveA) { ($depthMean[3] - $depthMean[2]) / ($depthMean[2] - $depthMean[1]) } else { $a / 100.0 }
        Add-Row 'sealed-box' "$name.albedo" 'measured wall albedo A' ([math]::Round($wallA, 4)) ("record (a = {0:N2})" -f ($a / 100.0)) (Status-For $cAlb $haveA)
        $expect = if ($haveA) { $depthMean[3] + ($depthMean[3] - $depthMean[2]) * $wallA / (1.0 - $wallA) } else { 1.0 / (1.0 - $wallA) }
        $base  = $sceneArgs + @('--expect', "$expect")
        # Raster boxes run at the scene resolution: the cache's update paths scale with pixels (one per 5x5), and
        # 320x240 starves it. 240 frames: with feedback the cache converges with time constant window / (1 - A).
        $rBase = @($Project, '--scene', (Join-Path $sceneDir "$name.luth"), '--width', '960', '--height', '540',
                   '--set', 'harness.sky=0', '--expect', "$expect")
        foreach ($mode in 'raster', 'pt') {
            $tag  = "$name.$mode"
            if ($mode -eq 'pt') { $argv = $base + @('--metrics', "$Out\$tag.json", '--hdr', "$Out\$tag.hdr", '--reference', '--frames', '4', '--spp', "$Spp") }
            else                { $argv = $rBase + @('--metrics', "$Out\$tag.json", '--hdr', "$Out\$tag.hdr", '--frames', '240') }
            $code = Invoke-Shot $argv "$Out\$tag.log"
            $j = Read-Json "$Out\$tag.json"
            $abs = if ($j) { $j.absolute } else { $null }
            $err = if ($abs) { [math]::Round($abs.meanRelErr, 4) } else { $null }
            # a = 0.8 at default settings keeps the GI firefly clamp's share (logged; this fixture is bright in
            # exposed units); its estimator is gated clamp-free below.
            $tol = if ($mode -eq 'pt') { 0.02 } elseif ($a -eq 80) { 0.10 } else { 0.05 }
            Add-Row 'sealed-box' $tag ("meanRelErr vs {0:N4}" -f $expect) $err "+/-$tol" (Status-For $code ($abs -and [math]::Abs($abs.meanRelErr) -le $tol))
        }
        # Controls: without the radiance cache the raster must fall back to one bounce and fail; with ReSTIR DI off
        # the emitter partition takes its other branch (the cluster loop owns the walls' direct light) and must hold.
        # At a = 0.3 one bounce is already within 5%, so the control could not fail there.
        $ctl = @()
        if ($a -ge 50) { $ctl += @{ Tag = 'cache-off (control)'; Set = @('--set', 'radianceCache.enabled=0', '--frames', '240'); MustFail = $true; Tol = 0.05 } }
        if ($a -eq 50) { $ctl += @{ Tag = 'DI off'; Set = @('--set', 'restirDi.enabled=0', '--frames', '240'); MustFail = $false; Tol = 0.05 } }
        if ($a -eq 80) { $ctl += @{ Tag = 'estimator (clamps off, 600 frames)'; MustFail = $false; Tol = 0.02
                                    Set = @('--set', 'restirGi.maxIndirect=1e6', '--set', 'radianceCache.fireflyClamp=1e6', '--frames', '600') } }
        foreach ($c in $ctl) {
            $tag  = "$name.raster.$(($c.Tag -replace '[^a-zA-Z0-9]', '_'))"
            $code = Invoke-Shot ($rBase + @('--metrics', "$Out\$tag.json") + $c.Set) "$Out\$tag.log"
            $j = Read-Json "$Out\$tag.json"
            $abs = if ($j) { $j.absolute } else { $null }
            $err = if ($abs) { [math]::Round($abs.meanRelErr, 4) } else { $null }
            $within = $abs -and [math]::Abs($abs.meanRelErr) -le $c.Tol
            $ok = if ($c.MustFail) { $abs -and -not $within } else { $within }
            Add-Row 'sealed-box' "$name.raster $($c.Tag)" ("meanRelErr vs {0:N4}" -f $expect) $err ($(if ($c.MustFail) { "outside +/-$($c.Tol)" } else { "+/-$($c.Tol)" })) (Status-For $code $ok)
        }
    }

    # Lights-off decay and light-on step in the brightest box: how long history keeps energy that is gone.
    $name = 'qa_box_a80'
    $code = Invoke-Shot @($Project, '--scene', (Join-Path $sceneDir "$name.luth"), '--width', '320', '--height', '240',
                          '--set', 'harness.sky=0', '--frames', '240',
                          '--sequence', "$Out\$name.seq.json", '--seq-frames', '220',
                          '--seq-event', '30:lights-off', '--seq-event', '120:lights-on') "$Out\$name.seq.log"
    $seq = Read-Json "$Out\$name.seq.json"
    if ($seq) {
        $off = $seq.events | Where-Object { $_.kind -eq 'lights-off' }
        $on  = $seq.events | Where-Object { $_.kind -eq 'lights-on' }
        # The cache's lighting-change window (2 updates, feedback time constant ~2 / (1 - A)) bounds both.
        Add-Row 'decay' $name 'frames to <1% after lights-off' $off.framesTo1pctOfStart '<=60' (Status-For $code ($off.framesTo1pctOfStart -ge 0 -and $off.framesTo1pctOfStart -le 60)) ("settled {0:N4}" -f $off.settled)
        Add-Row 'decay' $name 'frames to 90% after lights-on' $on.framesTo90pct '<=60' (Status-For $code ($on.framesTo90pct -ge 0 -and $on.framesTo90pct -le 60))
    }
    else { Add-Row 'decay' $name 'lights off / on response' $null '<=60 frames' 'VOID(no sequence)' }
}

# ---- Display chain: synthetic HDR at the composite ----
if ($Suites -contains 'display') {
    $scene = Join-Path $sceneDir 'qa_sphere_white_r50.luth'
    foreach ($look in 0, 1) {   # AgX, AgX Punchy: the one display transform and its look
        foreach ($inj in 2, 3) {
            $tag = "display_look${look}_inj${inj}"
            $code = Invoke-Shot @($Project, '--scene', $scene, '--width', '512', '--height', '288', '--frames', '4',
                                  '--set', "harness.inject=$inj", '--set', "postProcess.look=$look",
                                  '--set', 'postProcess.bloomIntensity=0', '--ldr-metrics', "$Out\$tag.json",
                                  '--shot', "$Out\$tag.png") "$Out\$tag.log"
            $j = Read-Json "$Out\$tag.json"
            if (-not $j) { Add-Row 'display' $tag 'ldr metrics' $null '' (Status-For $code $false); continue }
            if ($inj -eq 2) {
                $b = $j.bands[0]
                Add-Row 'display' $tag 'neutral ramp max R/G/B spread (codes)' $b.maxNeutralDevCode '<=1' (Status-For $code ($b.maxNeutralDevCode -le 1.0))
                Add-Row 'display' $tag 'monotonic drop (codes)' $b.maxMonotonicDropCode '0' (Status-For $code ($b.maxMonotonicDropCode -le 0.5))
                Add-Row 'display' $tag '18% grey code' ([math]::Round($b.grey18Code[1], 1)) 'record' (Status-For $code $true)
            } else {
                $white = @($j.bands | Where-Object { [math]::Min([math]::Min($_.endCode[0], $_.endCode[1]), $_.endCode[2]) -ge 240 }).Count
                Add-Row 'display' $tag 'hue bands reaching white' $white '6' (Status-For $code ($white -eq 6))
            }
        }
    }
    # Uniform field through bloom: a normalised pyramid returns the field unchanged.
    $codes = @{}; $cu = 0
    foreach ($bloom in 0, 1) {
        $tag = "display_uniform_bloom$bloom"
        $code = Invoke-Shot @($Project, '--scene', $scene, '--width', '512', '--height', '288', '--frames', '4',
                              '--set', 'harness.inject=1', '--set', 'postProcess.bloomThreshold=0',
                              '--set', "postProcess.bloomIntensity=$(if ($bloom) {0.5} else {0})",
                              '--ldr-metrics', "$Out\$tag.json") "$Out\$tag.log"
        $cu = [math]::Max($cu, $code)
        $j = Read-Json "$Out\$tag.json"
        $codes[$bloom] = if ($j) { $j.meanCode[1] } else { $null }
    }
    if ($codes[0] -ne $null -and $codes[1] -ne $null) {
        $d = [math]::Round($codes[1] - $codes[0], 2)
        Add-Row 'display' 'uniform field' 'bloom on - off (codes)' $d '+/-1' (Status-For $cu ([math]::Abs($d) -le 1.0))
    }
    else { Add-Row 'display' 'uniform field' 'bloom on - off (codes)' $null '+/-1' 'VOID(no metrics)' }
}

# ---- Signal correctness (fidelity Phase 1 exit criteria) ----
function Get-RoiStats([string] $pfm, [string[]] $rois) {
    $json = & python (Join-Path $PSScriptRoot 'hdr_stats.py') $pfm @rois
    return $json | ConvertFrom-Json
}

if ($Suites -contains 'signal') {
    # Grey patches: sRGB-coded stripes read back through the emissive slot (black albedo, F0 0, sky off)
    # must equal EOTF(code) on both texture paths and both renderers. The data-role copy is the negative
    # control: it must stay undecoded (code / 255), or the decode is not following the texture role.
    $codes = 32, 64, 128, 192, 240
    $rois  = 0..4 | ForEach-Object { '{0:F4},0.5,0.25' -f (0.0652 + ($_ + 0.5) / 5 * 0.8696) }
    $srgb  = $codes | ForEach-Object { $c = $_ / 255.0; if ($c -le 0.04045) { $c / 12.92 } else { [math]::Pow(($c + 0.055) / 1.055, 2.4) } }
    $raw   = $codes | ForEach-Object { $_ / 255.0 }
    foreach ($case in @(@{ Tex = 'bc7'; Exp = $srgb; Gate = 0.01 }, @{ Tex = 'rgba8'; Exp = $srgb; Gate = 0.01 },
                        @{ Tex = 'data'; Exp = $raw; Gate = 0.01 })) {
        foreach ($mode in 'raster', 'pt') {
            $tag   = "patches_$($case.Tex).$mode"
            $argv  = @($Project, '--scene', (Join-Path $sceneDir "qa_patches_emissive_$($case.Tex).luth"),
                       '--width', '1200', '--height', '240', '--hdr', "$Out\$tag.pfm", '--set', 'harness.sky=0')
            $argv += if ($mode -eq 'pt') { @('--reference', '--frames', '4', '--spp', '16') } else { @('--frames', '8') }
            $code  = Invoke-Shot $argv "$Out\$tag.log"
            $st    = Get-RoiStats "$Out\$tag.pfm" $rois
            if (-not $st) { Add-Row 'signal' $tag 'grey patches' $null '' (Status-For $code $false); continue }
            $worst = 0.0
            for ($k = 0; $k -lt 5; $k++) { $worst = [math]::Max($worst, [math]::Abs($st.rois[$k].meanLum / $case.Exp[$k] - 1)) }
            Add-Row 'signal' $tag 'grey patches max |rel err|' ([math]::Round($worst, 5)) ('<= {0}' -f $case.Gate) (Status-For $code ($worst -le $case.Gate))
        }
    }

    # Scale invariance: every emitter x s with the EV raised by log2(s) must leave the exposed image (what the
    # display transform receives) unchanged, on a fixture holding every emitter class. Seeds restart at warmup,
    # so the x1 rerun is the determinism control. x128 / EV+7 is the strict gate; x100 and x1/100 are the
    # REPORT's criterion. An absolute clamp, threshold or un-pre-exposed emitter fails it.
    $scene = Join-Path $sceneDir 'qa_emitters.luth'
    foreach ($mode in 'raster', 'pt') {
        $base = @($Project, '--scene', $scene, '--width', '480', '--height', '270', '--hdr-exposed')
        $base += if ($mode -eq 'pt') { @('--reference', '--frames', '4', '--spp', '32') } else { @('--frames', '24') }
        $ref  = "$Out\scale.$mode.base.pfm"
        $c0   = Invoke-Shot ($base + @('--hdr', $ref)) "$Out\scale.$mode.base.log"
        $cases = @(@{ Tag = 'x1 (control)'; S = 1; Ev = 0 }, @{ Tag = 'x128 EV+7'; S = 128; Ev = 7 },
                   @{ Tag = 'x100'; S = 100; Ev = [math]::Log(100, 2) }, @{ Tag = 'x1/100'; S = 0.01; Ev = -[math]::Log(100, 2) })
        foreach ($c in $cases) {
            $tag  = "scale.$mode.$($c.S)"
            $code = Invoke-Shot ($base + @('--hdr', "$Out\$tag.pfm", '--set', "harness.scale=$($c.S)",
                                           '--set', "harness.evOffset=$($c.Ev)")) "$Out\$tag.log"
            $v = (Hdr-Compare "$Out\$tag.pfm" $ref).relMSE
            Add-Row 'signal' "scale $mode $($c.Tag)" 'relMSE vs x1' $v '<= 1e-4' (Status-For ([math]::Max($c0, $code)) ($v -le 1e-4))
        }
    }

    # Sun in exactly one representation (make_reference_fixtures.py: qa_sun_*). A Lambert plane under an HDRI with
    # a sun must read albedo / pi x E of the SOURCE map, whether the engine extracts the sun or a light matching
    # it is authored. The negative control keeps the HDRI sun and adds the light: the path tracer must see it
    # twice. Raster cannot (its GI clamp and irradiance bake lose most of an unextracted disk, the defect
    # extraction removes), so the control is scored on the PT only.
    $sunEnv = Join-Path $PSScriptRoot 'fixtures\qa_sun_env.hdr'
    $sunExp = Read-Json (Join-Path $PSScriptRoot 'fixtures\qa_sun_expected.json')
    foreach ($case in @(@{ Scene = 'qa_sun_extract'; Want = 'one' }, @{ Scene = 'qa_sun_light'; Want = 'one' },
                        @{ Scene = 'qa_sun_double'; Want = 'two' })) {
        foreach ($mode in 'raster', 'pt') {
            if ($case.Want -eq 'two' -and $mode -eq 'raster') { continue }
            $tag  = "$($case.Scene).$mode"
            $argv = @($Project, '--scene', (Join-Path $sceneDir "$($case.Scene).luth"), '--env', $sunEnv,
                      '--width', '320', '--height', '240', '--expect', "$($sunExp.expected)", '--roi', '0.5,0.5,0.3',
                      '--metrics', "$Out\$tag.json")
            $argv += if ($mode -eq 'pt') { @('--reference', '--frames', '4', '--spp', '256') } else { @('--frames', '24') }
            $code = Invoke-Shot $argv "$Out\$tag.log"
            $m = Read-Json "$Out\$tag.json"
            $err = if ($m) { $m.absolute.meanRelErr } else { $null }
            if ($case.Want -eq 'one') {
                $gate = if ($mode -eq 'pt') { 0.02 } else { 0.03 }
                Add-Row 'signal' $tag 'plane vs closed form (one sun)' ([math]::Round($err, 5)) ('+/-{0}' -f $gate) (Status-For $code ($m -and [math]::Abs($err) -le $gate))
            } else {
                $want = $sunExp.doubleCounted / $sunExp.expected - 1
                Add-Row 'signal' $tag 'negative control: sun counted twice' ([math]::Round($err, 5)) ('~{0:N3} (fails one-sun gate)' -f $want) (Status-For $code ($m -and $err -gt 0.3))
            }
        }
    }

    # Exposure step: EV +3 mid-sequence with the scene unchanged. Histories are stored pre-exposed, so they must
    # be rescaled; the frames after the step then match a run that was at EV +3 all along.
    $seqArgs = @($Project, '--scene', $scene, '--width', '480', '--height', '270', '--hdr-exposed', '--frames', '24',
                 '--seq-frames', '40')
    $c1 = Invoke-Shot ($seqArgs + @('--sequence', "$Out\evstep.json", '--seq-event', '20:ev-up')) "$Out\evstep.log"
    $c2 = Invoke-Shot ($seqArgs + @('--sequence', "$Out\evsteady.json", '--set', 'harness.evOffset=3')) "$Out\evsteady.log"
    $a = Read-Json "$Out\evstep.json"; $b = Read-Json "$Out\evsteady.json"
    if ($a -and $b) {
        $worst = 0.0
        for ($f = 23; $f -le 30; $f++) { $worst = [math]::Max($worst, [math]::Abs($a.frames[$f] / $b.frames[$f] - 1)) }
        Add-Row 'signal' 'exposure step EV+3' 'max |step / steady - 1|, frames 3-10 after' ([math]::Round($worst, 5)) '<= 0.01' (Status-For ([math]::Max($c1, $c2)) ($worst -le 0.01))
    }
    else { Add-Row 'signal' 'exposure step EV+3' 'max |step / steady - 1|' $null '<= 0.01' 'VOID(no sequence)' }
}

# ---- Single-path contracts: every path evaluates the same BSDF, lights and visibility ----
if ($Suites -contains 'contracts') {
    $rois = Get-Content (Join-Path $PSScriptRoot 'fixtures\qa_contract_rois.json') -Raw | ConvertFrom-Json

    # Furnace spheres the raster cannot pass by construction (F0 = 0.5 metal, coat, sheen) plus the F0 = 1 ends,
    # scored against the path tracer: disc mean, and ring means so a grazing-angle error cannot hide in the disc.
    $roi = '0.5,0.5,0.415'
    foreach ($name in 'qa_sphere_metal50_r50', 'qa_sphere_coat_r50', 'qa_sphere_sheen_r50', 'qa_sphere_metal_r10', 'qa_sphere_metal_r100') {
        $base = @($Project, '--scene', (Join-Path $sceneDir "$name.luth"), '--width', '320', '--height', '240',
                  '--env', $uniformEnv, '--roi', $roi)
        # One float PT reference serves --compare and the ring scoring (RGBE read ~0.3-0.6 % low).
        $ref = "$Out\$name.pt.pfm"; $refF = $ref; $tst = "$Out\$name.raster.pfm"
        $c1 = Invoke-Shot ($base + @('--reference', '--frames', '4', '--spp', "$Spp", '--hdr', $ref)) "$Out\$name.pt.log"
        # Raster with ReSTIR GI off: the split-sum path carries the environment, so this scores the BSDF itself; the
        # half-res GI estimator's own bias is recorded by the fixtures suite's default-pipeline spheres.
        $c2 = Invoke-Shot ($base + @('--set', 'restirGi.enabled=0', '--frames', '32', '--hdr', $tst, '--compare', $ref,
                                     '--metrics', "$Out\$name.json")) "$Out\$name.raster.log"
        $m = Read-Json "$Out\$name.json"
        $discs = @('0.5,0.5,0.15', '0.5,0.5,0.30', '0.5,0.5,0.415')
        $rr = Roi-Lum $refF $discs; $rt = Roi-Lum $tst $discs
        $worst = 0.0
        for ($k = 0; $k -lt 3; $k++) {
            $inR = if ($k -eq 0) { 0.0 } else { $rr[$k - 1].meanLum * $rr[$k - 1].pixels }
            $inT = if ($k -eq 0) { 0.0 } else { $rt[$k - 1].meanLum * $rt[$k - 1].pixels }
            $nIn = if ($k -eq 0) { 0 } else { $rr[$k - 1].pixels }
            $ringR = ($rr[$k].meanLum * $rr[$k].pixels - $inR) / ($rr[$k].pixels - $nIn)
            $ringT = ($rt[$k].meanLum * $rt[$k].pixels - $inT) / ($rt[$k].pixels - $nIn)
            $worst = [math]::Max($worst, [math]::Abs($ringT / $ringR - 1))
        }
        $code = [math]::Max($c1, $c2)
        Add-Row 'contracts' $name 'raster/PT lumRatio' ([math]::Round($m.meanLumRatio, 4)) '1+/-0.02' (Status-For $code ([math]::Abs($m.meanLumRatio - 1) -le 0.02)) ("relMSE {0:N4}" -f $m.relMSE)
        Add-Row 'contracts' $name 'worst ring raster/PT' ([math]::Round($worst, 4)) '<=0.03' (Status-For $code ($worst -le 0.03))
    }

    # DI estimator: ReSTIR DI time-averaged over 64 frames (full-res, no denoiser, no clamp, no boiling filter,
    # no TAA) against the exhaustive shadowed cluster loop on the same pixels. Then the default pipeline's
    # denoise/upsample bias, recorded against the same loop.
    $diScene = Join-Path $sceneDir 'qa_di_lights.luth'
    $diBase  = @($Project, '--scene', $diScene, '--width', '480', '--height', '360', '--set', 'renderMode=0',
                 '--set', 'harness.sky=0', '--set', 'reflections.enabled=0', '--set', 'restirGi.enabled=0',
                 '--set', 'postProcess.taaEnabled=0')
    $raw = @('--set', 'restirDi.halfResolution=0', '--set', 'svgfDi.enabled=0', '--set', 'svgfDiSpec.enabled=0',
             '--set', 'restirDi.diSpecClamp=0', '--set', 'restirDi.boilingStrength=0')
    $loop = "$Out\qa_di_lights.loop.pfm"
    $c1 = Invoke-Shot ($diBase + @('--set', 'restirDi.enabled=0', '--frames', '16', '--hdr', $loop)) "$Out\qa_di_lights.loop.log"
    $e = Invoke-DiSeeds ($diBase + $raw + @('--frames', '16')) $loop "$Out\qa_di_lights"
    $c3 = Invoke-Shot ($diBase + @('--frames', '48', '--hdr', "$Out\qa_di_lights.default.pfm", '--compare', $loop,
                                   '--metrics', "$Out\qa_di_lights.default.json")) "$Out\qa_di_lights.default.log"
    $d = Read-Json "$Out\qa_di_lights.default.json"
    if ($e) { Add-Row 'contracts' 'DI estimator (time-avg) vs loop' "meanLumRatio, mean of $($e.N) seeds" ([math]::Round($e.Mean, 4)) '1+/-0.01, seed sd<=0.015' (Status-For ([math]::Max($c1, $e.Code)) ([math]::Abs($e.Mean - 1) -le 0.01 -and $e.Sd -le 0.015)) ("sd {0:N4}, relMSE {1:N4}" -f $e.Sd, $e.RelMSE) }
    else    { Add-Row 'contracts' 'DI estimator (time-avg) vs loop' 'meanLumRatio' $null '1+/-0.01' 'VOID(no metrics)' }
    if ($d) { Add-Row 'contracts' 'DI default pipeline vs loop' 'meanLumRatio' ([math]::Round($d.meanLumRatio, 4)) 'record' (Status-For ([math]::Max($c1, $c3)) $true) ("relMSE {0:N4}" -f $d.relMSE) }
    else    { Add-Row 'contracts' 'DI default pipeline vs loop' 'meanLumRatio' $null 'record' 'VOID(no metrics)' }

    # Glossy floor, one point light at a shallow angle: the DI irradiance (shade mode 19, full res, no denoiser) against
    # I NoL / d^2, on the specular highlight, where the reservoir target is ~1e4 times the irradiance, and beside it.
    # Without spatial reuse every sample is the same one and the estimator is exact, so the gate is tight. With it the
    # neighbours' targets span orders of magnitude: one seed's 256-frame mean scatters 5% (sd, 8 seeds, mean 1.001).
    $shBase = @($Project, '--scene', (Join-Path $sceneDir 'qa_di_shallow.luth'), '--width', '480', '--height', '360',
                '--set', 'renderMode=0', '--set', 'harness.sky=0', '--set', 'postProcess.taaEnabled=0', '--shade', '19',
                '--set', 'restirDi.halfResolution=0', '--set', 'svgfDi.enabled=0', '--set', 'svgfDiSpec.enabled=0',
                '--set', 'restirDi.boilingStrength=0', '--frames', '64')
    foreach ($v in @(@{ Tag = 'temporal only'; File = 'nospatial'; Seeds = 1; Frames = 16;  Gate = 0.01; Set = @('--set', 'restirDi.spatialNeighbours=0') },
                     @{ Tag = 'with spatial';  File = 'spatial';   Seeds = 4; Frames = 256; Gate = 0.10; Set = @() })) {
        $csh = 0; $sum = @{ highlight = 0.0; beside = 0.0 }; $n = 0
        for ($k = 0; $k -lt $v.Seeds; $k++) {
            $stem = "$Out\qa_di_shallow.$($v.File)$k"
            Remove-Item "$stem.pfm" -ErrorAction SilentlyContinue
            $csh = [math]::Max($csh, (Invoke-Shot ($shBase + $v.Set + @('--set', "harness.seedSalt=$k", '--sequence', "$stem.seq.json",
                                                   '--seq-frames', "$($v.Frames)", '--hdr', "$stem.pfm")) "$stem.log"))
            if (-not (Test-Path "$stem.pfm")) { continue }
            foreach ($r in 'highlight', 'beside') { $sum[$r] += (Roi-Lum "$stem.pfm" @(($rois.shallow.$r.roi -join ',')))[0].meanLum / $rois.shallow.$r.irradiance }
            $n++
        }
        foreach ($r in 'highlight', 'beside') {
            $q = if ($n -eq $v.Seeds) { $sum[$r] / $n } else { $null }
            $st = if ($null -eq $q) { 'VOID(no image)' } else { Status-For $csh ([math]::Abs($q - 1) -le $v.Gate) }
            Add-Row 'contracts' "DI irradiance, shallow light, $($v.Tag): $r" 'DI / closed form' $(if ($null -ne $q) { [math]::Round($q, 4) }) "1+/-$($v.Gate)" $st "$n seed(s)"
        }
    }

    # Long horizon: the default pipeline time-averaged over 512 frames after a 64-frame warm-up. ReSTIR's reuse
    # chain makes the whole image's mean swing by several percent over ~100-frame periods, so one frame (or a
    # short average) cannot see a steady bias under that swing. The energy rows pair a run with the same run, its
    # SVGF channel off: the reservoirs never read the denoised image, so both share the swing and the ratio is
    # SVGF's own energy balance, almost noise-free (the half-res upscale runs in both, the loop row scores it).
    function Full-Lum([string] $f) {
        if (-not (Test-Path $f)) { return $null }
        return (Roi-Lum $f @('0.5,0.5,2'))[0].meanLum
    }
    $lh  = @('--frames', '64', '--seq-frames', '512')
    $dl  = "$Out\qa_di_lights.long.pfm"; $dlo = "$Out\qa_di_lights.long.nodenoise.pfm"
    $c4 = Invoke-Shot ($diBase + $lh + @('--sequence', "$Out\qa_di_lights.long.seq.json", '--hdr', $dl,
                                         '--compare', $loop, '--metrics', "$Out\qa_di_lights.long.json")) "$Out\qa_di_lights.long.log"
    $c5 = Invoke-Shot ($diBase + @('--set', 'svgfDi.enabled=0', '--set', 'svgfDiSpec.enabled=0') + $lh +
                       @('--sequence', "$Out\qa_di_lights.long.nodenoise.seq.json", '--hdr', $dlo)) "$Out\qa_di_lights.long.nodenoise.log"
    $l = Read-Json "$Out\qa_di_lights.long.json"
    if ($l) { Add-Row 'contracts' 'DI default pipeline vs loop (512-frame avg)' 'meanLumRatio' ([math]::Round($l.meanLumRatio, 4)) '1+/-0.03' (Status-For ([math]::Max($c1, $c4)) ([math]::Abs($l.meanLumRatio - 1) -le 0.03)) ("relMSE {0:N4}" -f $l.relMSE) }
    else    { Add-Row 'contracts' 'DI default pipeline vs loop (512-frame avg)' 'meanLumRatio' $null '1+/-0.03' 'VOID(no metrics)' }
    $ld = Full-Lum $dl; $lo = Full-Lum $dlo
    $en = if ($null -ne $ld -and $lo -gt 0) { $ld / $lo } else { $null }
    $st = if ($null -eq $en) { 'VOID(no image)' } else { Status-For ([math]::Max($c4, $c5)) ([math]::Abs($en - 1) -le 0.01) }
    Add-Row 'contracts' 'DI denoise energy (512-frame avg)' 'SVGF on / off' $(if ($null -ne $en) { [math]::Round($en, 4) }) '1+/-0.01' $st

    # The same pairing for ReSTIR GI, DI on the exact loop so the GI share (on minus the GI-off loop image) is all
    # that differs.
    $gi  = $diBase + @('--set', 'restirDi.enabled=0', '--set', 'restirGi.enabled=1', '--frames', '64', '--seq-frames', '256')
    $gl  = "$Out\qa_di_lights.gi.pfm"; $glo = "$Out\qa_di_lights.gi.nodenoise.pfm"
    $c6 = Invoke-Shot ($gi + @('--sequence', "$Out\qa_di_lights.gi.seq.json", '--hdr', $gl)) "$Out\qa_di_lights.gi.log"
    $c7 = Invoke-Shot ($gi + @('--set', 'svgfGi.enabled=0', '--sequence', "$Out\qa_di_lights.gi.nodenoise.seq.json",
                               '--hdr', $glo)) "$Out\qa_di_lights.gi.nodenoise.log"
    $g0 = Full-Lum $loop; $g1 = Full-Lum $gl; $g2 = Full-Lum $glo
    $ge = if ($null -ne $g1 -and $null -ne $g2 -and ($g2 - $g0) -gt 0) { ($g1 - $g0) / ($g2 - $g0) } else { $null }
    $st = if ($null -eq $ge) { 'VOID(no image)' } else { Status-For ([math]::Max($c6, $c7)) ([math]::Abs($ge - 1) -le 0.03) }
    Add-Row 'contracts' 'GI denoise energy (256-frame avg)' 'SVGF on / off, GI share' $(if ($null -ne $ge) { [math]::Round($ge, 4) }) '1+/-0.03' $st

    # ReSTIR GI reuse must not change the mean: the raw GI channel (shade mode 18, full res, no denoiser, no boiling
    # filter) on a board of labels floating over a backplate under an uneven sky, with temporal + spatial reuse against
    # the same estimator without any. Domains that cannot see a sample but still claim it read 0.86 here.
    $giEnv = Join-Path $PSScriptRoot 'fixtures\qa_studio_env.hdr'
    $giRe  = @($Project, '--scene', (Join-Path $sceneDir 'khronos_TextureSettingsTest_native.luth'), '--width', '480', '--height', '360',
               '--env', $giEnv, '--hdr-exposed', '--camera', '0,0,28.0893,0,0,0,30', '--shade', '18', '--set', 'renderMode=0',
               '--set', 'postProcess.taaEnabled=0', '--set', 'reflections.enabled=0', '--set', 'restirGi.halfResolution=0',
               '--set', 'svgfGi.enabled=0', '--set', 'restirGi.boilingStrength=0', '--frames', '64')
    $rOn = "$Out\gi_reuse.on.pfm"; $rOff = "$Out\gi_reuse.off.pfm"
    Remove-Item $rOn, $rOff -ErrorAction SilentlyContinue
    $c8 = Invoke-Shot ($giRe + @('--seq-frames', '256', '--sequence', "$Out\gi_reuse.on.json", '--hdr', $rOn)) "$Out\gi_reuse.on.log"
    $c9 = Invoke-Shot ($giRe + @('--set', 'restirGi.spatialNeighbours=0', '--set', 'restirGi.temporalMCap=0', '--seq-frames', '512',
                                 '--sequence', "$Out\gi_reuse.off.json", '--hdr', $rOff)) "$Out\gi_reuse.off.log"
    $q = $null
    if ((Test-Path $rOn) -and (Test-Path $rOff)) { $q = (Roi-Lum $rOn @('0.5,0.5,0.45'))[0].meanLum / (Roi-Lum $rOff @('0.5,0.5,0.45'))[0].meanLum }
    $st = if ($null -eq $q) { 'VOID(no image)' } else { Status-For ([math]::Max($c8, $c9)) ([math]::Abs($q - 1) -le 0.01) }
    Add-Row 'contracts' 'GI reuse energy (time-avg)' 'reuse on / off, board' $(if ($null -ne $q) { [math]::Round($q, 4) }) '1+/-0.01' $st

    # The same at half resolution with TAA jitter, where the receiver point and the rasterized point differ: history
    # shifted from the wrong one of the two compounds a Jacobian every frame (1.63 here, 8.7 on Sponza).
    $giH = @($giRe | ForEach-Object { $_ -replace 'taaEnabled=0', 'taaEnabled=1' -replace 'halfResolution=0', 'halfResolution=1' })
    $hOn = "$Out\gi_reuse_half.on.pfm"; $hOff = "$Out\gi_reuse_half.off.pfm"
    Remove-Item $hOn, $hOff -ErrorAction SilentlyContinue
    $c8 = Invoke-Shot ($giH + @('--seq-frames', '256', '--sequence', "$Out\gi_reuse_half.on.json", '--hdr', $hOn)) "$Out\gi_reuse_half.on.log"
    $c9 = Invoke-Shot ($giH + @('--set', 'restirGi.spatialNeighbours=0', '--set', 'restirGi.temporalMCap=0', '--seq-frames', '512',
                                '--sequence', "$Out\gi_reuse_half.off.json", '--hdr', $hOff)) "$Out\gi_reuse_half.off.log"
    $q = $null
    if ((Test-Path $hOn) -and (Test-Path $hOff)) { $q = (Roi-Lum $hOn @('0.5,0.5,0.45'))[0].meanLum / (Roi-Lum $hOff @('0.5,0.5,0.45'))[0].meanLum }
    $st = if ($null -eq $q) { 'VOID(no image)' } else { Status-For ([math]::Max($c8, $c9)) ([math]::Abs($q - 1) -le 0.015) }
    Add-Row 'contracts' 'GI reuse energy, half res + TAA' 'reuse on / off, board' $(if ($null -ne $q) { [math]::Round($q, 4) }) '1+/-0.015' $st

    # The same room moved away from the world origin is the same image. A float32 matrix with the translation inside
    # puts reconstructed points (and the depth they come from) behind their own wall there, and bounce rays start inside it.
    $farRef = "$Out\far.0.pfm"
    $farCode = 0
    foreach ($o in @('0', '0', '0'), @('70', '0', '50'), @('200', '0', '150')) {
        $tag = "far.$($o[0])"
        & python (Join-Path $PSScriptRoot 'translate_scene.py') (Join-Path $sceneDir 'qa_box_a80.luth') "$Out\$tag.luth" @o
        Remove-Item "$Out\$tag.pfm" -ErrorAction SilentlyContinue
        $c = Invoke-Shot @($Project, '--scene', "$Out\$tag.luth", '--width', '480', '--height', '360', '--set', 'renderMode=0',
                           '--set', 'harness.sky=0', '--frames', '64', '--seq-frames', '128', '--sequence', "$Out\$tag.seq.json",
                           '--hdr', "$Out\$tag.pfm") "$Out\$tag.log"
        $farCode = [math]::Max($farCode, $c)
        if ($o[0] -eq '0') { continue }
        $q = if ((Test-Path $farRef) -and (Test-Path "$Out\$tag.pfm")) { (Full-Lum "$Out\$tag.pfm") / (Full-Lum $farRef) } else { $null }
        $st = if ($null -eq $q) { 'VOID(no image)' } else { Status-For $farCode ([math]::Abs($q - 1) -le 0.01) }
        Add-Row 'contracts' "closed room moved by ($($o -join ', ')) m" 'final image, moved / at origin' $(if ($null -ne $q) { [math]::Round($q, 4) }) '1+/-0.01' $st
    }

    # Nothing moves in that room but the camera, 25 cm a frame: 1 km out the resolve must not read that as object motion, which
    # drops history (every pixel of it did with absolute matrices). Walls that do move are the control that the counter counts.
    & python (Join-Path $PSScriptRoot 'translate_scene.py') (Join-Path $sceneDir 'qa_box_a80.luth') "$Out\far.move.luth" 811.3 7.7 583.1
    foreach ($v in @(@{ Tag = 'camera'; Case = 'camera moving 1 km out, static room'; Entity = 'Camera' },
                     @{ Tag = 'wall'; Case = 'control: the walls move'; Entity = 'Wall' })) {
        $walk = @()
        for ($i = 1; $i -le 12; $i++) {
            $walk += @('--seq-event', ("{0}:warp:{1},{2}" -f $i, $v.Entity, ((@((810.1 + 0.2 * $i), (7.7 + 0.03 * $i), (583.9 - 0.15 * $i)) | ForEach-Object { $_.ToString('0.###', [cultureinfo]::InvariantCulture) }) -join ',')))
        }
        $share = -1.0; $stem = "$Out\far.move.$($v.Tag)"
        Remove-Item "$stem.A.bin", "$stem.B.bin" -ErrorAction SilentlyContinue
        $c = Invoke-Shot (@($Project, '--scene', "$Out\far.move.luth", '--width', '1920', '--height', '1080', '--set', 'renderMode=0', '--frames', '32',
                            '--seq-frames', '12', '--sequence', "$stem.json", '--dump', "TaaHighlightA=$stem.A.bin", '--dump', "TaaHighlightB=$stem.B.bin") + $walk) "$stem.log"
        foreach ($t in 'A', 'B') {
            if (Test-Path "$stem.$t.bin") { $share = [math]::Max($share, ((& python $hdrStats --negative "$stem.$t.bin") | ConvertFrom-Json).share) }
        }
        $ok = if ($v.Tag -eq 'wall') { $share -gt 0.001 } else { $share -ge 0 -and $share -le 1e-4 }
        $st = if ($share -lt 0) { 'VOID(no image)' } else { Status-For $c $ok }
        Add-Row 'contracts' $v.Case 'share of px read as a moving object' $(if ($share -ge 0) { [math]::Round($share, 6) }) $(if ($v.Tag -eq 'wall') { '>0.001 (caught)' } else { '<=1e-4' }) $st
    }

    # The reflection denoiser keeps a rough lobe's energy. The defaults do not: bright hits are rare there, and the firefly
    # clamp against the 3x3 neighbourhood (svgfSpec.antiFireflySigma 8) deletes them, but without it they sparkle. Known
    # limit, owned by the NRD denoiser (denoise-reconstruct sub-task E): that row holds it to 12%, and the row with the clamp
    # off judges the rest of the filter.
    foreach ($name in 'qa_sphere_metal_r30', 'qa_sphere_metal_r50') {
        $sp = @($Project, '--scene', (Join-Path $sceneDir "$name.luth"), '--width', '480', '--height', '360', '--env', $giEnv,
                '--hdr-exposed', '--set', 'renderMode=0', '--set', 'postProcess.taaEnabled=0', '--frames', '64', '--seq-frames', '128')
        $sOff = "$Out\$name.refl.off.pfm"
        Remove-Item $sOff -ErrorAction SilentlyContinue
        $c10 = Invoke-Shot ($sp + @('--set', 'svgfSpec.enabled=0', '--sequence', "$Out\$name.refl.off.json", '--hdr', $sOff)) "$Out\$name.refl.off.log"
        foreach ($v in @(@{ Tag = 'noclamp'; Case = 'clamp off'; Gate = 0.02; Set = @('--set', 'svgfSpec.antiFireflySigma=0'); Note = '' },
                         @{ Tag = 'default'; Case = 'default clamp'; Gate = 0.12; Set = @(); Note = 'known limit, goal 1+/-0.02, owner: denoise-reconstruct E' })) {
            $sOn = "$Out\$name.refl.$($v.Tag).pfm"
            Remove-Item $sOn -ErrorAction SilentlyContinue
            $c11 = Invoke-Shot ($sp + $v.Set + @('--sequence', "$Out\$name.refl.$($v.Tag).json", '--hdr', $sOn)) "$Out\$name.refl.$($v.Tag).log"
            $q = $null
            if ((Test-Path $sOn) -and (Test-Path $sOff)) { $q = (Roi-Lum $sOn @('0.5,0.5,0.40'))[0].meanLum / (Roi-Lum $sOff @('0.5,0.5,0.40'))[0].meanLum }
            $st = if ($null -eq $q) { 'VOID(no image)' } else { Status-For ([math]::Max($c10, $c11)) ([math]::Abs($q - 1) -le $v.Gate) }
            Add-Row 'contracts' "reflection denoise energy, $name, $($v.Case)" 'SVGF on / off, disc' $(if ($null -ne $q) { [math]::Round($q, 4) }) "1+/-$($v.Gate)" $st $v.Note
        }
    }

    # Spot shadows on every receiver class: the slab covers the whole cone, so floor, transparent quad and fog below
    # it must go dark; each ROI is divided by the castShadows = false twin (which must itself be lit).
    $spotLum = @{}
    foreach ($v in 'qa_spot_shadow', 'qa_spot_noshadow') {
        $f = "$Out\$v.pfm"
        $c = Invoke-Shot @($Project, '--scene', (Join-Path $sceneDir "$v.luth"), '--width', '320', '--height', '240',
                           '--set', 'renderMode=0', '--set', 'harness.sky=0', '--fog', 'on',
                           '--frames', '48', '--hdr', $f) "$Out\$v.log"
        $l = Roi-Lum $f @(($rois.spot.floor -join ','), ($rois.spot.quad -join ','), ($rois.spot.fog -join ','))
        $spotLum[$v] = @{ code = $c; floor = $l[0].meanLum; quad = $l[1].meanLum; fog = $l[2].meanLum }
    }
    foreach ($r in 'floor', 'quad', 'fog') {
        $lit = $spotLum['qa_spot_noshadow'][$r]; $sh = $spotLum['qa_spot_shadow'][$r]
        $ratio = if ($lit -gt 0) { $sh / $lit } else { $null }
        $code = [math]::Max($spotLum['qa_spot_shadow'].code, $spotLum['qa_spot_noshadow'].code)
        Add-Row 'contracts' "spot shadow: $r" 'shadowed / unshadowed' ([math]::Round($ratio, 4)) '<=0.05' (Status-For $code ($lit -gt 1e-4 -and $ratio -le 0.05)) ("lit {0:N5}" -f $lit)
    }

    # Light-slot stability: a 4x4 grid of short-range lights, Grid00 removed at frame 20 and re-added at 40. The gate
    # audits the engine's real slot assignment every frame: no slot may change light while occupied, nor take a new
    # light inside the quarantine. Under ReSTIR's bias-corrected reuse a renamed slot is unbiased (identity shift on
    # the light index) and only drops the pool's history, a transient the per-frame image noise cannot separate
    # reliably, so the image is recorded, not gated. Spare is enabled the frame after Grid00
    # leaves. Negative controls, each must be caught: harness.denseLightSlots re-indexes every frame (renames) and
    # harness.slotQuarantine=0 hands Grid00's slot to Spare at once (early reuse). Validation-clean is the exit code.
    $b = $rois.slots.b -join ','
    $slotArgs = @($Project, '--scene', (Join-Path $sceneDir 'qa_light_slots.luth'), '--width', '320', '--height', '240',
                  '--set', 'renderMode=0', '--set', 'harness.sky=0', '--roi', $b, '--frames', '32') + $raw + @(
                  '--seq-frames', '60', '--seq-event', '20:disable:Grid00', '--seq-event', '21:enable:Spare',
                  '--seq-event', '40:enable:Grid00')
    foreach ($v in @(@{ Tag = 'stable'; Extra = @() }, @{ Tag = 'dense'; Extra = @('--set', 'harness.denseLightSlots=1') },
                     @{ Tag = 'noquarantine'; Extra = @('--set', 'harness.slotQuarantine=0') })) {
        $c = Invoke-Shot ($slotArgs + $v.Extra + @('--sequence', "$Out\qa_light_slots.$($v.Tag).seq.json")) "$Out\qa_light_slots.$($v.Tag).log"
        $seq = Read-Json "$Out\qa_light_slots.$($v.Tag).seq.json"
        if (-not $seq) { Add-Row 'contracts' "light slots ($($v.Tag))" 'slot renames + early reuses' $null 'present' 'VOID(no sequence)'; continue }
        $bad = $seq.lightSlots.renames + $seq.lightSlots.earlyReuse
        $f = @($seq.frames); $ref0 = ($f[10..19] | Measure-Object -Average).Average
        $static = ($f[10..19] | ForEach-Object { [math]::Abs($_ / $ref0 - 1) } | Measure-Object -Maximum).Maximum
        $after  = ($f[20..59] | ForEach-Object { [math]::Abs($_ / $ref0 - 1) } | Measure-Object -Maximum).Maximum
        $note = "renames {0}, early reuse {1}; Grid15 pool max dev {2:N4} (static {3:N4})" -f $seq.lightSlots.renames, $seq.lightSlots.earlyReuse, $after, $static
        if ($v.Tag -eq 'stable') {
            Add-Row 'contracts' 'light slots: remove/add Grid00' 'slot renames + early reuses' $bad '0' (Status-For $c ($bad -eq 0)) $note
        } else {
            Add-Row 'contracts' "light slots: negative control ($($v.Tag))" 'slot renames + early reuses' $bad '>0 (caught)' (Status-For $c ($bad -gt 0)) $note
        }
    }
}

# ---- History: per-view reset event, history validity, scene-global resources ----
# Two-run equivalence: a transition (cut, relight, scene switch, realloc, resize) must produce, from the reset frame
# on, exactly the frames a reset at the destination produces. Run A transitions at frame 10; run B sits at the
# destination and resets at 10 through the same carrier, so frames after the reset share scene, seeds and frames
# since reset, and any history that survived the reset (a ghost of A's state) makes them differ. Scored on the image
# the post chain reads (after TAA). Each negative control keeps history through the reset (all channels, or one via
# harness.historyIgnore) and must fail by a wide margin.
if ($Suites -contains 'history') {
    $hDir = Join-Path $Out 'history'
    $seqCompare = Join-Path $PSScriptRoot 'seq_compare.py'
    $sceneA = Join-Path $sceneDir 'qa_history_a.luth'
    $sceneB = Join-Path $sceneDir 'qa_history_b.luth'
    $camY   = '2.6,1.4,3.2,-1.0,0.6,-1.5,55'
    $relight = @('--seq-event', '10:set:Key:Transform.position=[1.9,1.2,1.2]', '--seq-event', '10:set:Key:PointLight.color=[0.25,0.5,1.0]',
                 '--seq-event', '10:set:Fill:Transform.position=[-2.0,2.6,-2.0]', '--seq-event', '10:set:Fill:PointLight.color=[0.6,1.0,0.6]',
                 '--seq-event', '10:reset-scene')
    $eqGate = 1e-6; $ctlGate = 1e-5

    function Run-History([string] $tag, [string] $scene, [string[]] $extra, [int] $w = 320, [int] $h = 240) {
        $dir = Join-Path $hDir $tag
        if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
        New-Item -ItemType Directory -Force $dir | Out-Null
        $argv = @($Project, '--scene', $scene, '--width', "$w", '--height', "$h", '--frames', '32', '--seq-frames', '22',
                  '--seq-post-taa', '--seq-dump', $dir, '--seq-dump-from', '8', '--set', 'renderMode=0',
                  '--set', 'radianceCache.enabled=0',   # scene-global: warmed differently by the two runs by design
                  '--sequence', "$dir\seq.json") + $extra
        $code = Invoke-Shot $argv "$dir\run.log"
        return @{ code = $code; dir = $dir; seq = (Read-Json "$dir\seq.json") }
    }
    function First-Reset($run) {
        if (-not $run.seq) { return -1 }
        $r = @($run.seq.resets)
        for ($i = 10; $i -lt $r.Count; $i++) { if ($r[$i] -ne 0) { return $i } }
        return -1
    }
    function Max-RelMse($a, $b, [int] $first) {
        $j = (& python $seqCompare $a.dir $b.dir $first 10) | ConvertFrom-Json
        if (-not $j -or $j.relMSE.Count -eq 0) { return $null }
        return ($j.relMSE | Measure-Object -Maximum).Maximum
    }

    # Run-to-run floor: the same run twice.
    $b1 = Run-History 'relight.B'  $sceneB @('--seq-event', '10:reset-scene')
    $b2 = Run-History 'relight.B2' $sceneB @('--seq-event', '10:reset-scene')
    $floor = Max-RelMse $b2 $b1 11
    Add-Row 'history' 'run-to-run floor' 'max relMSE, frames 11-20' $floor 'record' (Status-For ([math]::Max($b1.code, $b2.code)) ($floor -ne $null))

    $cases = @(
        @{ Name = 'camera cut';   A = @($sceneA, @('--seq-event', "10:cut:$camY"));            B = @($sceneA, @('--camera', $camY, '--seq-event', '10:reset')) },
        @{ Name = 'relight';      A = @($sceneA, $relight);                                     B = $null },
        @{ Name = 'scene switch'; A = @($sceneA, @('--seq-event', "10:scene:$sceneB"));         B = @($sceneB, @('--seq-event', "10:scene:$sceneB")) },
        @{ Name = 'camera switch'; A = @($sceneA, @('--seq-event', '10:camera:Camera2'));       B = @($sceneA, @('--seq-event', '0:camera:Camera2', '--seq-event', '10:reset-scene')) },
        # Legacy kernel: it blends whatever the fresh (zeroed) history holds, so skipping the reset shows. The jittered one
        # reads zero samples in it and starts over by itself, which leaves the control nothing to fail on.
        @{ Name = 'GI half-res toggle (in-place realloc)'; A = @($sceneA, @('--set', 'upscaler.kernel=0', '--set', 'restirGi.halfResolution=1', '--seq-event', '10:set:restirGi.halfResolution=0'));
           B = @($sceneA, @('--set', 'upscaler.kernel=0', '--set', 'restirGi.halfResolution=0', '--seq-event', '10:reset')) },
        @{ Name = 'fog relight';  A = @($sceneA, ($relight + @('--fog', 'on')));                B = @($sceneB, @('--seq-event', '10:reset-scene', '--fog', 'on')) }
    )
    $relightA = $null
    foreach ($c in $cases) {
        $tag = $c.Name.ToLower() -replace '[^a-z]', ''
        $a = Run-History "$tag.A" $c.A[0] $c.A[1]
        $b = if ($c.B) { Run-History "$tag.B" $c.B[0] $c.B[1] } else { $b1 }
        if ($c.Name -eq 'relight') { $relightA = $a }
        $ctlExtra = if ($c.Name -eq 'fog relight') { @('--set', 'harness.historyIgnore=2') } else { @('--set', 'harness.historyReset=0') }
        $ctl = Run-History "$tag.ctl" $c.A[0] ($c.A[1] + $ctlExtra)
        $fa = First-Reset $a; $fb = First-Reset $b
        $code = [math]::Max([math]::Max($a.code, $b.code), $ctl.code)
        $eq  = if ($fa -ge 0) { Max-RelMse $a $b $fa } else { $null }
        $cv  = if ($fa -ge 0) { Max-RelMse $ctl $b $fa } else { $null }
        Add-Row 'history' "$($c.Name): transition == reset at destination" 'max relMSE after reset' $eq ("<={0:E0}, reset frame equal" -f $eqGate) (Status-For $code ($eq -ne $null -and $eq -le $eqGate -and $fa -eq $fb)) ("reset frame {0} / {1}, reasons 0x{2:X}" -f $fa, $fb, $(if ($fa -ge 0) { $a.seq.resets[$fa] } else { 0 }))
        $ctlName = if ($c.Name -eq 'fog relight') { 'negative control (fog keeps history)' } else { 'negative control (no reset)' }
        Add-Row 'history' "$($c.Name): $ctlName" 'max relMSE after reset' $cv (">={0:E0} (fails)" -f $ctlGate) (Status-For $code ($cv -ne $null -and $cv -ge $ctlGate))
    }

    # GTAO through the camera cut, scored in the AO shade mode with TAA off: AO is lighting-independent (the relight
    # cannot show it) and modulates only the IBL ambient, too little to read in the lit image.
    $aoMode = @('--shade', '17', '--set', 'postProcess.taaEnabled=0')
    $gtA = Run-History 'cut.gtao.A'   $sceneA (@('--seq-event', "10:cut:$camY") + $aoMode)
    $gtB = Run-History 'cut.gtao.B'   $sceneA (@('--camera', $camY, '--seq-event', '10:reset') + $aoMode)
    $gtC = Run-History 'cut.gtao.ctl' $sceneA (@('--seq-event', "10:cut:$camY", '--set', 'harness.historyIgnore=512') + $aoMode)
    $fg = First-Reset $gtA
    $gtCode = [math]::Max([math]::Max($gtA.code, $gtB.code), $gtC.code)
    $eq = if ($fg -ge 0) { Max-RelMse $gtA $gtB $fg } else { $null }
    $cv = if ($fg -ge 0) { Max-RelMse $gtC $gtB $fg } else { $null }
    Add-Row 'history' 'camera cut, AO view: transition == reset at destination' 'max relMSE after reset' $eq ("<={0:E0}" -f $eqGate) (Status-For $gtCode ($eq -ne $null -and $eq -le $eqGate))
    Add-Row 'history' 'camera cut, AO view: control, GTAO keeps history' 'max relMSE after reset' $cv (">={0:E0} (fails)" -f $ctlGate) (Status-For $gtCode ($cv -ne $null -and $cv -ge $ctlGate))

    # Finite scrub: a NaN (or Inf) block injected into scene colour every frame must give exactly the image a black
    # block gives, after TAA (HDR) and on screen (LDR); with every scrub off the NaN spreads (control). TAA off scores
    # the LDR (the post input is then raw scene colour); PT mode injects into the path tracer's samples.
    $scrubModes = @(@{ Tag = 'taa'; Extra = @(); Hdr = $true }, @{ Tag = 'notaa'; Extra = @('--set', 'postProcess.taaEnabled=0'); Hdr = $false },
                    @{ Tag = 'pt'; Extra = @('--set', 'renderMode=1'); Hdr = $true })
    foreach ($m in $scrubModes) {
        $runs = @{}
        foreach ($k in @(@{ N = 'zero'; S = @('--set', 'harness.injectNonFinite=3') }, @{ N = 'nan'; S = @('--set', 'harness.injectNonFinite=1') },
                         @{ N = 'inf'; S = @('--set', 'harness.injectNonFinite=2') },
                         @{ N = 'ctl'; S = @('--set', 'harness.injectNonFinite=1', '--set', 'harness.noScrub=1') })) {
            $tag = "scrub.$($m.Tag).$($k.N)"
            $runs[$k.N] = Run-History $tag $sceneA ($m.Extra + $k.S + @('--shot', (Join-Path (Join-Path $hDir $tag) 'shot.png')))
        }
        $code = ($runs.Values | ForEach-Object { $_.code } | Measure-Object -Maximum).Maximum
        foreach ($k in @('nan', 'inf', 'ctl')) {
            $ldr = (& python $hdrStats --compare (Join-Path $runs[$k].dir 'shot.png') (Join-Path $runs.zero.dir 'shot.png')) | ConvertFrom-Json
            $hdr = if ($m.Hdr) { Max-RelMse $runs[$k] $runs.zero 8 } else { $null }
            $worst = if ($null -ne $hdr) { [math]::Max($ldr.relMSE, $hdr) } else { $ldr.relMSE }
            $note = "LDR {0:E2}{1}, non-finite {2}" -f $ldr.relMSE, $(if ($null -ne $hdr) { (", HDR {0:E2}" -f $hdr) } else { '' }), $ldr.nonFinite
            if ($k -eq 'ctl') {
                Add-Row 'history' "finite scrub ($($m.Tag)): control, scrub off" 'relMSE vs zero block' $worst (">={0:E0} (fails)" -f $ctlGate) (Status-For $code ($worst -ge $ctlGate)) $note
            } else {
                Add-Row 'history' "finite scrub ($($m.Tag)): $k block == zero block" 'max relMSE (LDR, post-TAA HDR)' $worst ("<={0:E0}" -f $eqGate) (Status-For $code ($worst -le $eqGate)) $note
            }
        }
    }

    # Teleport: the Gloss cube jumps to the same depth beside the warm key light. Marked (Scene::MarkTeleported), its
    # pixels take zero motion and every history restarts there; unmarked (warp), the denoisers reproject its old
    # lighting. Ghost frames are scored on the cube's new pixels against a run whose scene-carried reset lands on the
    # jump's own render (reset-scene; a camera reset would land a render apart from the edit). The
    # motion rows read the jump frame itself: a scene edit made after frame N is scored at N + 2, so the event at 9
    # lands on the last sequence frame, which the dump also reads (the control proves it is the jump frame).
    $ghostPy = Join-Path $PSScriptRoot 'ghost.py'
    $tpPos = 'Gloss,-1.4,0.5,0.4'; $tpRoi = '0.3407,0.5096,0.03'
    $tpRef = Run-History 'teleport.ref'  $sceneA @('--seq-event', "10:warp:$tpPos", '--seq-event', '10:reset-scene')
    $tpRun = Run-History 'teleport.flag' $sceneA @('--seq-event', "10:teleport:$tpPos")
    $tpCtl = Run-History 'teleport.ctl'  $sceneA @('--seq-event', "10:warp:$tpPos")
    $tpCode = [math]::Max([math]::Max($tpRef.code, $tpRun.code), $tpCtl.code)
    $gF = ((& python $ghostPy $tpRun.dir $tpRef.dir 10 $tpRoi) | ConvertFrom-Json).ghostFrames
    $gC = ((& python $ghostPy $tpCtl.dir $tpRef.dir 10 $tpRoi) | ConvertFrom-Json).ghostFrames
    Add-Row 'history' 'teleport: ghost frames on the moved object' 'ghost frames' $gF '<=1' (Status-For $tpCode ($null -ne $gF -and $gF -le 1))
    Add-Row 'history' 'teleport: control, unmarked jump' 'ghost frames' $gC '>=3 (fails)' (Status-For $tpCode ($null -ne $gC -and $gC -ge 3))
    $tpMv = foreach ($t in @(@{ N = 'flag'; K = 'teleport' }, @{ N = 'ctl'; K = 'warp' })) {
        $dir = Join-Path $hDir "teleport.mv.$($t.N)"
        New-Item -ItemType Directory -Force $dir | Out-Null
        $c = Invoke-Shot @($Project, '--scene', $sceneA, '--width', '320', '--height', '240', '--frames', '32', '--seq-frames', '12',
                          '--set', 'renderMode=0', '--sequence', "$dir\seq.json", '--seq-event', "9:$($t.K):$tpPos",
                          '--dump', "SlimMotion=$dir\mv.hdr") "$dir\run.log"
        $mm = Select-String -Path "$dir\run.log" -Pattern "dump 'SlimMotion'.*maxAbs \(([^,]+), ([^,]+)," | Select-Object -Last 1
        @{ code = $c; px = $(if ($mm) { [math]::Max([double]$mm.Matches[0].Groups[1].Value * 160, [double]$mm.Matches[0].Groups[2].Value * 120) } else { $null }) }
    }
    # Marked: the static-view floor (RG16F motion, de-jitter rounding; ~5e-5 px here), the zero-motion gate's bound.
    Add-Row 'history' 'teleport: jump-frame motion, marked' 'max |mv| px' $tpMv[0].px '<1e-3' (Status-For $tpMv[0].code ($null -ne $tpMv[0].px -and $tpMv[0].px -lt 1e-3))
    Add-Row 'history' 'teleport: jump-frame motion, unmarked (control)' 'max |mv| px' $tpMv[1].px '>0.1' (Status-For $tpMv[1].code ($null -ne $tpMv[1].px -and $tpMv[1].px -gt 0.1))

    # GTAO temporal: the AO shade mode (17) with TAA off, a static view. Accumulation must cut the per-pixel noise at
    # least in half and keep the spatial-only mean (no darkening from the reprojection).
    $ao = foreach ($t in @(@{ N = 'temporal'; S = @() }, @{ N = 'spatial'; S = @('--set', 'gtao.temporal=0') })) {
        $dir = Join-Path $hDir "gtao.$($t.N)"
        New-Item -ItemType Directory -Force $dir | Out-Null
        $c = Invoke-Shot (@($Project, '--scene', $sceneA, '--width', '320', '--height', '240', '--frames', '32', '--seq-frames', '64',
                            '--set', 'renderMode=0', '--set', 'postProcess.taaEnabled=0', '--shade', '17',
                            '--sequence', "$dir\seq.json") + $t.S) "$dir\run.log"
        $j = Read-Json "$dir\seq.json"
        @{ code = $c; cov = $(if ($j) { $j.temporalCoV.mean }); mean = $(if ($j) { ($j.frames | Measure-Object -Average).Average }) }
    }
    $aoCode = [math]::Max($ao[0].code, $ao[1].code)
    $drop = if ($ao[0].cov -gt 0) { $ao[1].cov / $ao[0].cov } else { $null }
    $meanErr = if ($ao[1].mean -gt 0) { [math]::Abs($ao[0].mean / $ao[1].mean - 1) } else { $null }
    Add-Row 'history' 'GTAO temporal: AO noise, spatial / temporal CoV' 'ratio' $drop '>=2' (Status-For $aoCode ($null -ne $drop -and $drop -ge 2)) ("CoV {0:N4} -> {1:N4}" -f $ao[1].cov, $ao[0].cov)
    Add-Row 'history' 'GTAO temporal: 64-frame mean AO vs spatial only' 'relative error' $meanErr '<=0.01' (Status-For $aoCode ($null -ne $meanErr -and $meanErr -le 0.01))

    # A moved occluder: the Gloss cube jumps, and the AO it left behind and the AO it brings must not lag. Scored on the
    # surfaces whose AO the jump changed (ao_change.py), against a run that starts with the cube there. Its own history
    # would hold the old place for a while, so it resets after the jump.
    $aoPy = Join-Path $PSScriptRoot 'ao_change.py'
    $aoView = @('--shade', '17', '--set', 'postProcess.taaEnabled=0', '--seq-frames', '40')
    $mvRef = Run-History 'gtao.move.ref' $sceneA ($aoView + @('--seq-event', "0:warp:$tpPos", '--seq-event', '2:reset-scene'))
    $mvOld = Run-History 'gtao.move.old' $sceneA $aoView
    $mvNew = Run-History 'gtao.move'     $sceneA ($aoView + @('--seq-event', "10:warp:$tpPos"))
    $mvCtl = Run-History 'gtao.move.ctl' $sceneA ($aoView + @('--seq-event', "10:warp:$tpPos", '--set', 'harness.gtaoNoChange=1'))
    $mvCode = ($mvRef, $mvOld, $mvNew, $mvCtl | ForEach-Object { $_.code } | Measure-Object -Maximum).Maximum
    $lag  = (& python $aoPy $mvNew.dir $mvRef.dir $mvOld.dir 10) | ConvertFrom-Json
    $lagC = (& python $aoPy $mvCtl.dir $mvRef.dir $mvOld.dir 10) | ConvertFrom-Json
    Add-Row 'history' 'GTAO temporal: lag behind a moved occluder' 'frames' $lag.lagFrames '<=3' (Status-For $mvCode ($null -ne $lag.lagFrames -and $lag.pixels -ge 500 -and $lag.lagFrames -le 3)) ("{0} pixels, error {1:N3} on the first frame" -f $lag.pixels, $lag.error[0])
    Add-Row 'history' 'GTAO temporal: control, the move ignored' 'frames' $lagC.lagFrames '>=8 (fails)' (Status-For $mvCode ($null -ne $lagC.lagFrames -and $lagC.lagFrames -ge 8))

    # One control per channel on the relight: that channel alone keeps its history through the reset.
    foreach ($ch in @(@('TAA', 1), @('ReSTIR DI', 4), @('ReSTIR GI', 8), @('SVGF DI', 16), @('SVGF DI specular', 32), @('SVGF GI', 64), @('SVGF reflections', 128))) {
        $tag = 'relight.ignore' + $ch[1]
        $r = Run-History $tag $sceneA ($relight + @('--set', "harness.historyIgnore=$($ch[1])"))
        $fa = First-Reset $relightA
        $cv = if ($fa -ge 0) { Max-RelMse $r $b1 $fa } else { $null }
        Add-Row 'history' "relight: control, $($ch[0]) keeps history" 'max relMSE after reset' $cv (">={0:E0} (fails)" -f $ctlGate) (Status-For $r.code ($cv -ne $null -and $cv -ge $ctlGate))
    }

    # Path tracer: its reset hash already restarts on relights and cuts, so the view reset is checked in place.
    foreach ($v in @(@{ Tag = 'pt'; Extra = @() }, @{ Tag = 'pt.ignore'; Extra = @('--set', 'harness.historyIgnore=256') })) {
        $r = Run-History $v.Tag $sceneA (@('--set', 'renderMode=1', '--seq-event', '10:reset') + $v.Extra)
        $s = @($r.seq.ptSamples)
        $restart = ($s.Count -gt 12) -and ($s[11] -lt $s[10])
        if ($v.Tag -eq 'pt') {
            Add-Row 'history' 'path tracer: reset restarts the accumulation' 'samples frames 10 -> 11' ("{0} -> {1}" -f $s[10], $s[11]) 'drops' (Status-For $r.code $restart)
        } else {
            Add-Row 'history' 'path tracer: control (keeps accumulating)' 'samples frames 10 -> 11' ("{0} -> {1}" -f $s[10], $s[11]) 'no drop (fails)' (Status-For $r.code (-not $restart))
        }
    }

    # Resize releases the whole ViewResources, so the view starts empty by construction (the control cannot leak).
    $ra = Run-History 'resize.A' $sceneA @('--seq-event', '10:resize:400x300', '--set', 'harness.sceneProbe=1')
    $rb = Run-History 'resize.B' $sceneA @('--seq-event', '10:reset') 400 300
    $fa = First-Reset $ra
    $eq = if ($fa -ge 0) { Max-RelMse $ra $rb $fa } else { $null }
    Add-Row 'history' 'resize: transition == reset at destination' 'max relMSE after reset' $eq ("<={0:E0}" -f $eqGate) (Status-For ([math]::Max($ra.code, $rb.code)) ($eq -ne $null -and $eq -le $eqGate)) ("reasons 0x{0:X} (fresh view)" -f $(if ($fa -ge 0) { $ra.seq.resets[$fa] } else { 0 }))

    # Scene-global probe: one stamp per frame survives a cut and a resize, and restarts after a scene change.
    $pc = Run-History 'probe.cut'   $sceneA @('--seq-event', "10:cut:$camY", '--set', 'harness.sceneProbe=1')
    $ps = Run-History 'probe.scene' $sceneA @('--seq-event', "10:scene:$sceneB", '--set', 'harness.sceneProbe=1')
    foreach ($p in @(@{ Name = 'cut'; R = $pc; Survive = $true }, @{ Name = 'resize'; R = $ra; Survive = $true }, @{ Name = 'scene switch'; R = $ps; Survive = $false })) {
        $run = @($p.R.seq.sceneProbe)
        $steps = @(); for ($i = 9; $i -lt $run.Count; $i++) { $steps += ($run[$i] - $run[$i - 1]) }
        $drops = @($steps | Where-Object { $_ -ne 1 }).Count
        $ok = if ($p.Survive) { $drops -eq 0 } else { $drops -eq 1 -and ($run | Measure-Object -Minimum).Minimum -le 2 }
        $want = if ($p.Survive) { 'grows by 1 every frame' } else { 'one restart, then grows by 1' }
        Add-Row 'history' "scene-global probe across $($p.Name)" 'run length, frames 8-21' (($run | Select-Object -Skip 8) -join ',') $want (Status-For $p.R.code $ok)
    }

    # Survival: what must NOT reset. Small camera moves, a light switch and an exposure step keep every history.
    $camX = '0,2.2,6.5,0,0.458,0,55'
    $inv = [cultureinfo]::InvariantCulture   # '-f' follows the user's locale; sscanf wants '.' decimals
    $moves = @(); for ($i = 0; $i -lt 6; $i++) { $moves += @('--seq-event', [string]::Format($inv, '{0}:move:{1:F2},2.2,6.5,{1:F2},0.458,0,55', 10 + $i, 0.05 * ($i + 1))) }
    $survive = Run-History 'survive' $sceneA (@('--camera', $camX) + $moves + @('--seq-event', '17:lights-off', '--seq-event', '18:lights-on', '--seq-event', '19:ev-up'))
    $resets = @($survive.seq.resets | Where-Object { $_ -ne 0 }).Count
    Add-Row 'history' 'survival: moves, lights off/on, EV step' 'renders with a reset' $resets '0' (Status-For $survive.code ($resets -eq 0))

    $st  = Run-History 'static'      $sceneA @('--seq-frames', '40')
    $stc = Run-History 'static.ctl'  $sceneA @('--seq-frames', '40', '--set', 'harness.historyReset=2')
    $cs = $st.seq.temporalCoV.mean; $cc = $stc.seq.temporalCoV.mean
    $quiet = @($st.seq.resets | Where-Object { $_ -ne 0 }).Count
    Add-Row 'history' 'survival: static view' 'renders with a reset / temporal CoV' ("{0} / {1:N4}" -f $quiet, $cs) '0 resets' (Status-For $st.code ($quiet -eq 0))
    # 1.5x: GI reuse is quiet enough without history that a reset every render reads about 1.8x the static view.
    Add-Row 'history' 'survival: control (reset every render)' 'temporal CoV' ([math]::Round($cc, 4)) ('>={0:N4} (1.5x static)' -f (1.5 * $cs)) (Status-For $stc.code ($cc -ge 1.5 * $cs))
}

# ---- Denoiser inputs ----
# What a denoiser is handed, against values the geometry dictates (denoise_inputs.py): the packed guides, and the hit
# distances of ReSTIR GI and DI in a closed, evenly lit box.
if ($Suites -contains 'denoise') {
    $dnDir = Join-Path $Out 'denoise'
    $dnPy  = Join-Path $PSScriptRoot 'denoise_inputs.py'
    function Run-Inputs([string] $tag, [string] $scene, [string[]] $textures, [string[]] $extra) {
        $dir = Join-Path $dnDir $tag
        New-Item -ItemType Directory -Force $dir | Out-Null
        $argv = @($Project, '--scene', (Join-Path $sceneDir "$scene.luth"), '--width', '480', '--height', '360', '--frames', '48',
                  '--set', 'renderMode=0', '--shot', "$dir\shot.png") + $extra
        foreach ($t in $textures) { $argv += @('--dump', "$t=$dir\$t.bin") }
        return @{ code = (Invoke-Shot $argv "$dir\run.log"); dir = $dir }
    }
    function Read-Inputs([string] $mode, $run) { return (& python $dnPy $mode $run.dir) | ConvertFrom-Json }

    $guides = @('GuideViewZ', 'GuideNormalRoughness', 'SlimNormal', 'SlimRoughness')
    $pk  = Run-Inputs 'packing' 'smoke_helmet' $guides @('--set', 'harness.denoiseGuides=1')
    $pkj = Read-Inputs 'packing' $pk
    Add-Row 'denoise' 'packed normal == slim normal' 'max angle, degrees' $pkj.normal_deg '<0.5' (Status-For $pk.code ($pkj -and $pkj.normal_deg -lt 0.5 -and $pkj.lower_hemisphere -gt 0.05)) ("{0:P0} of the normals point to -z" -f $pkj.lower_hemisphere)
    Add-Row 'denoise' 'packed roughness == slim roughness' 'max error' $pkj.roughness_abs '<=1/255' (Status-For $pk.code ($pkj -and $pkj.roughness_abs -le 1 / 255)) ("roughness {0:N3} to {1:N3}" -f $pkj.roughness_range[0], $pkj.roughness_range[1])
    Add-Row 'denoise' 'view Z on sky' 'smallest value' $pkj.sky_min_z 'finite, >=1e6' (Status-For $pk.code ($pkj -and $pkj.finite -and $pkj.sky_min_z -ge 1e6))

    # Unjittered: the rays the checker builds go through the pixel centres.
    $bx  = Run-Inputs 'box' 'qa_box_a50' $guides @('--set', 'harness.denoiseGuides=1', '--set', 'harness.jitter=0')
    $bxj = Read-Inputs 'box' $bx
    Add-Row 'denoise' 'view Z in a closed box' 'max relative error' $bxj.viewZ_rel '<1e-3' (Status-For $bx.code ($bxj -and $bxj.viewZ_rel -lt 1e-3))
    Add-Row 'denoise' 'packed normal in a closed box' 'max angle, degrees' $bxj.normal_deg '<0.5' (Status-For $bx.code ($bxj -and $bxj.normal_deg -lt 0.5))

    # The distance from the camera instead of the surface reads 0.88, with a worst tile 0.34 off.
    $hd  = Run-Inputs 'hitdist' 'qa_box_a50' @('RestirGiDI', 'RestirDI') @()
    $hdj = Read-Inputs 'hitdist' $hd
    foreach ($s in @(@{ N = 'GI'; V = $hdj.gi }, @{ N = 'DI'; V = $hdj.di })) {
        $ok = $s.V -and [math]::Abs($s.V.ratio - 1) -le 0.05 -and $s.V.worst_tile -le 0.2 -and $s.V.sampled -ge 0.99
        Add-Row 'denoise' "$($s.N) hit distance in a closed box" 'mean / closed form' $s.V.ratio '1+/-0.05, worst tile <=0.2' (Status-For $hd.code $ok) ("worst tile {0:N3}, {1:P2} of the pixels sampled" -f $s.V.worst_tile, $s.V.sampled)
    }
}

# ---- Asset links ----
# The harness must refuse a scene whose ids are dead, leave the project's files alone, and not pay per frame for
# emitters that do not move. The project is generated (make_link_fixtures.py) and thrown away.
if ($Suites -contains 'links') {
    $lp = Join-Path $Out 'links_project'
    $mk = Join-Path $PSScriptRoot 'make_link_fixtures.py'
    if (Test-Path $lp) { Remove-Item -Recurse -Force $lp }
    & python $mk $lp
    $proj = Join-Path $lp 'Links.luthproj'
    function Shot-Link([string] $scene, [string[]] $extra) {
        $argv = @($proj, '--scene', (Join-Path $lp "assets\scenes\$scene.luth"), '--width', '320', '--height', '180',
                  '--log', "$Out\links_$scene.json") + $extra
        return Invoke-Shot $argv "$Out\links_$scene.log"
    }
    # The scene names a material only the import makes: the first run must wait for it, not call it dead.
    $c = Shot-Link 'imported' @('--frames', '8', '--shot', "$Out\links_import.png", '--import')
    $mats = @(Get-ChildItem (Join-Path $lp 'assets\models\ball_Materials') -Filter *.mat -ErrorAction SilentlyContinue).Count
    Add-Row 'links' 'live links, --import' 'exit / materials written' "$c / $mats" '0 / >=1' $(if ($c -eq 0 -and $mats -ge 1) { 'PASS' } else { 'FAIL' })
    # A model import with a pending material rewrite, the state that once let a capture edit the project.
    & python $mk --refresh $lp
    $before = & python $mk --state $lp
    $c = Shot-Link 'glow' @('--frames', '8', '--shot', "$Out\links_ro.png")
    $cooked = @(Select-String -Path "$Out\links_glow.log" -Pattern "GeometryCook: 'ball.obj'").Count
    $same = $before -eq (& python $mk --state $lp)
    Add-Row 'links' 'capture with a pending reimport' 'reimported / assets untouched' "$cooked / $same" '1 / True' (Status-For $c ($cooked -eq 1 -and $same))

    # What a read-only run could not write stays owed: the next one imports the model again.
    $c = Shot-Link 'glow' @('--frames', '8', '--shot', "$Out\links_ro2.png")
    $again = @(Select-String -Path "$Out\links_glow.log" -Pattern "GeometryCook: 'ball.obj'").Count
    Add-Row 'links' 'pending reimport stays pending' 'reimported' $again '1' (Status-For $c ($again -eq 1))

    $ms = @{}; $ct = 0
    foreach ($on in 'true', 'false') {
        $c = Shot-Link 'glow' @('--frames', '120', '--shot', "$Out\links_t.png", '--timing', "$Out\links_$on.json", '--set', "emissiveLights.enabled=$on")
        $ct = [math]::Max($ct, $c)
        $ms[$on] = (Read-Json "$Out\links_$on.json").frames.renderStageMs.mean
    }
    $d = $ms['true'] - $ms['false']
    Add-Row 'links' '180k static emissive triangles' "render stage ms over off ($Config)" ([math]::Round($d, 2)) '<=2.0' (Status-For $ct ($d -le 2.0)) ("on {0:N2}, off {1:N2}" -f $ms['true'], $ms['false'])
    foreach ($s in 'dead_material', 'dead_model', 'dead_texture', 'broken_material') {
        if ($s -eq 'broken_material') { & python $mk --broken $lp }
        $c = Shot-Link $s @('--frames', '8', '--shot', "$Out\links_$s.png")
        $said = @(Select-String -Path "$Out\links_$s.log" -Pattern 'has dead asset links').Count
        Add-Row 'links' $s 'exit / errors logged' "$c / $said" '5 / 1' $(if ($c -eq 5 -and $said -eq 1) { 'PASS' } else { 'FAIL' })
    }

    # Without --log: a shader that does not compile must still end the run with exit 2. It compiles in the background,
    # so the run renders long enough for the error to land.
    Remove-Item (Join-Path $lp 'assets\materials\broken.mat*')   # its import error alone would exit 2
    & python $mk --bad-shader $lp
    $c = Invoke-Shot @($proj, '--scene', (Join-Path $lp 'assets\scenes\glow.luth'), '--width', '320', '--height', '180',
                       '--frames', '1500', '--shot', "$Out\links_bad_shader.png") "$Out\links_bad_shader.log"
    $said = @(Select-String -Path "$Out\links_bad_shader.log" -Pattern 'bad_frag').Count -gt 0
    Add-Row 'links' 'shader compile error, no --log' 'exit / error logged' "$c / $said" '2 / True' $(if ($c -eq 2 -and $said) { 'PASS' } else { 'FAIL' })

    Remove-Item -Recurse -Force $lp
}

# ---- Material import contract (Khronos sample models + blend coverage) ----
# Each gate reads what an importer or the material decode must get right from a glTF: factor x texture, tangent
# handedness, per-axis samplers, IOR + KHR_materials_specular, clearcoat, emissive strength, and blend coverage in
# both tiers. Fixtures: samples/assets/models/khronos (ATTRIBUTION.md) and make_blend_fixtures.py. ROIs assume 512x384.
if ($Suites -contains 'materials') {
    $mw = @('--width', '512', '--height', '384', '--env', $uniformEnv)
    $bt = @{ raster = @('--set', 'renderMode=0', '--frames', '32'); pt = @('--reference', '--frames', '4', '--spp', '128') }
    $cam = @('--camera', '0,0,5.4419,0,0,0,30')
    function Shot-Mat([string] $tag, [string] $scene, [string[]] $extra) {
        $f = "$Out\mat_$tag.pfm"
        $c = Invoke-Shot (@($Project, '--scene', (Join-Path $sceneDir "$scene.luth")) + $mw + $extra + @('--hdr', $f)) "$Out\mat_$tag.log"
        return @{ File = $f; Code = $c }
    }
    function Rgb([string] $file, [string[]] $list) {
        # A failed capture writes no image: zeros keep the suite going, and its exit code marks the row VOID.
        if (-not (Test-Path $file)) { return @($list | ForEach-Object { , @(0.0, 0.0, 0.0) }) }
        $j = (& python $hdrStats $file @list) | ConvertFrom-Json
        return @($j.rois | ForEach-Object { , @($_.meanRgb) })
    }
    function Lum($c) { return 0.2126 * $c[0] + 0.7152 * $c[1] + 0.0722 * $c[2] }
    function Worst-Channel($c, $ref) {   # largest channel difference over the reference's brightest channel
        $peak = [math]::Max([math]::Max($ref[0], [math]::Max($ref[1], $ref[2])), 1e-9)
        return (0..2 | ForEach-Object { [math]::Abs($c[$_] - $ref[$_]) } | Measure-Object -Maximum).Maximum / $peak
    }

    # Factor x texture: the probe is the tangent-test material with metallic factor 0 over a map with metal in B.
    $p = Shot-Mat 'factor_probe' 'khronos_FactorProbe' ($cam + @('--shade', '14', '--frames', '16'))
    $q = Shot-Mat 'factor_ctrl' 'khronos_NormalTangentMirrorTest' ($cam + @('--shade', '14', '--frames', '16'))
    $r = (Rgb $p.File @('0.645,0.47,0.12'))[0][0] / [math]::Max((Rgb $q.File @('0.645,0.47,0.12'))[0][0], 1e-9)
    Add-Row 'materials' 'factor x metal-rough map' 'probe/control metallic' ([math]::Round($r, 3)) '<0.5' (Status-For ([math]::Max($p.Code, $q.Code)) ($r -lt 0.5)) 'metallic factor 0 must zero the map (1 = factor ignored)'

    # Tangent handedness: each tile's normal gradient (right-left X, top-bottom Y) matches the Geometry tile's.
    $n = Shot-Mat 'tangent_normals' 'khronos_NormalTangentMirrorTest' ($cam + @('--shade', '3', '--frames', '16'))
    $worst = 0.0
    foreach ($block in @(@(0.270, 0.328, 0.387, 0.447), @(0.555, 0.613, 0.672, 0.730))) {
        foreach ($v in 0.286, 0.383, 0.479, 0.573, 0.669) {
            $g = @()
            foreach ($u in $block) {
                $s = Rgb $n.File @(('{0},{1},0.007' -f ($u + 0.009), $v), ('{0},{1},0.007' -f ($u - 0.009), $v),
                                   ('{0},{1},0.007' -f $u, ($v - 0.012)), ('{0},{1},0.007' -f $u, ($v + 0.012)))
                $g += , @(($s[0][0] - $s[1][0]), ($s[2][1] - $s[3][1]))
            }
            $den = [math]::Abs($g[0][0]) + [math]::Abs($g[0][1])
            for ($k = 1; $k -lt 4; $k++) {
                $e = ([math]::Abs($g[$k][0] - $g[0][0]) + [math]::Abs($g[$k][1] - $g[0][1])) / [math]::Max($den, 1e-9)
                $worst = [math]::Max($worst, $e)
            }
        }
    }
    Add-Row 'materials' 'tangent mirror (NormalTangentMirrorTest)' 'worst tile gradient error' ([math]::Round($worst, 3)) '<0.25' (Status-For $n.Code ($worst -lt 0.25)) 'mirrored UV tiles vs the geometry tile (a flip reads ~2)'

    # Samplers: every Test cell matches its Sample-pass cell (green check), clamp and mirror per axis included.
    $t = Shot-Mat 'samplers' 'khronos_TextureSettingsTest' ($cam + @('--frames', '32', '--set', 'renderMode=0'))
    $rowsV = [ordered]@{ 'clamp s' = 0.427; 'clamp t' = 0.497; 'repeat s' = 0.566; 'repeat t' = 0.635; 'mirror s' = 0.705; 'mirror t' = 0.774 }
    foreach ($k in $rowsV.Keys) {
        $s = Rgb $t.File @(('0.521,{0},0.018' -f $rowsV[$k]), ('0.630,{0},0.018' -f $rowsV[$k]))
        $d = [math]::Abs([math]::Log(($s[0][1] / [math]::Max($s[0][0], 1e-9)) / ($s[1][1] / [math]::Max($s[1][0], 1e-9))))
        Add-Row 'materials' "sampler $k (TextureSettingsTest)" '|ln G/R test - ln G/R pass|' ([math]::Round($d, 3)) '<0.25' (Status-For $t.Code ($d -lt 0.25)) 'red X = the sampler was not imported'
    }
    # At native scale and under the sky alone: the traced light of an opaque back face, 0.1 m in front of another plane
    # (the shrunk scene above hides that gap inside the ray-origin offset).
    # Both draw paths: the GPU-driven buckets and the per-object loop set the facing state separately.
    foreach ($path in @(@{ Tag = 'GPU-driven'; Id = 'double_sided'; Set = @() }, @{ Tag = 'per-object'; Id = 'double_sided_obj'; Set = @('--set', 'geometry.gpuDriven=false') })) {
        $t = Shot-Mat $path.Id 'khronos_TextureSettingsTest_native' (@('--camera', '0,0,28.0893,0,0,0,30', '--frames', '32', '--set', 'renderMode=0') + $path.Set)
        $s = Rgb $t.File @('0.521,0.358,0.018', '0.630,0.358,0.018')
        $d = (Lum $s[0]) / [math]::Max((Lum $s[1]), 1e-9)
        Add-Row 'materials' "double-sided back face (TextureSettingsTest, $($path.Tag))" 'test/pass lum' ([math]::Round($d, 3)) '1+/-0.15' (Status-For $t.Code ([math]::Abs($d - 1) -le 0.15)) 'dark = opaque back faces missing from the prepass and the slim G-buffer'
    }

    # IOR + KHR_materials_specular on black dielectrics (reflection only): IOR 1 reflects nothing; specular 0.25 is a quarter of 1.
    $i = Shot-Mat 'ior' 'khronos_IORTestGrid' ($cam + @('--frames', '64', '--set', 'renderMode=0'))
    $s = Rgb $i.File @('0.51,0.743,0.03', '0.51,0.545,0.03', '0.43,0.545,0.03')
    $r1 = (Lum $s[0]) / [math]::Max((Lum $s[1]), 1e-9); $r2 = (Lum $s[2]) / [math]::Max((Lum $s[1]), 1e-9)
    Add-Row 'materials' 'IOR 1.0 vs 1.5 (IORTestGrid)' 'reflectance ratio' ([math]::Round($r1, 3)) '<0.05' (Status-For $i.Code ($r1 -lt 0.05)) 'F0 = 0 at IOR 1 (1 = IOR not imported)'
    Add-Row 'materials' 'specular 0.25 vs 1 (IORTestGrid)' 'reflectance ratio' ([math]::Round($r2, 3)) '0.25+/-0.08' (Status-For $i.Code ([math]::Abs($r2 - 0.25) -le 0.08)) 'KHR_materials_specular factor'

    # Clearcoat: the coated column reflects more than its base layer.
    $c = Shot-Mat 'clearcoat' 'khronos_ClearCoatTest' ($cam + @('--frames', '64', '--set', 'renderMode=0'))
    $s = Rgb $c.File @('0.586,0.243,0.022', '0.5,0.243,0.022')
    $r = (Lum $s[0]) / [math]::Max((Lum $s[1]), 1e-9)
    Add-Row 'materials' 'clearcoat (ClearCoatTest simple)' 'coated/base lum' ([math]::Round($r, 3)) '>1.10' (Status-For $c.Code ($r -gt 1.10)) '1 = clearcoat not imported'

    # Emissive strength 1, 2, 4, 8, 16: each cube twice the previous one.
    $e = Shot-Mat 'emissive' 'khronos_EmissiveStrengthTest' (@('--camera', '-1.8648,2.0979,4.6621,0,0,0,30', '--frames', '32',
                                                             '--set', 'renderMode=0', '--set', 'harness.sun=0', '--set', 'harness.sky=0'))
    $s = Rgb $e.File @('0.305,0.49,0.02', '0.40,0.465,0.02', '0.50,0.445,0.02', '0.59,0.43,0.02', '0.68,0.415,0.02')
    $worst = 0.0
    for ($k = 1; $k -lt 5; $k++) { $worst = [math]::Max($worst, [math]::Abs((Lum $s[$k]) / [math]::Max((Lum $s[$k - 1]), 1e-9) - 2)) }
    Add-Row 'materials' 'emissive strength ladder' 'worst |step ratio - 2|' ([math]::Round($worst, 3)) '<0.25' (Status-For $e.Code ($worst -lt 0.25)) 'KHR_materials_emissive_strength'

    # Alpha cutoff 0.25 / default 0.5 / 0.75 (AlphaBlendModeTest): the gradient bar is cut exactly at its green arrow, in
    # both tiers. Bar texels read G/R > 1.3, the wall behind < 1.1; 12 px either side of the arrow is 0.12 of the bar.
    foreach ($mode in 'raster', 'pt') {
        $ab = Shot-Mat "cutoff_$mode" 'khronos_AlphaBlendModeTest' (@('--camera', '0,1.7977,5.1363,0,0.05,0,14') + $bt[$mode])
        foreach ($cut in @(@{ C = '0.25'; U = 0.518; Y = 185 }, @{ C = '0.5'; U = 0.713; Y = 209 }, @{ C = '0.75'; U = 0.908; Y = 234 })) {
            $s = Rgb $ab.File @(('{0},{1},0.015' -f $cut.U, (($cut.Y - 12) / 384)), ('{0},{1},0.015' -f $cut.U, (($cut.Y + 12) / 384)))
            $above = $s[0][1] / [math]::Max($s[0][0], 1e-9); $below = $s[1][1] / [math]::Max($s[1][0], 1e-9)
            Add-Row 'materials' ("alpha cutoff {0} ({1})" -f $cut.C, $mode) 'G/R above | below arrow' ('{0:N2} | {1:N2}' -f $above, $below) '<1.1 | >1.3' (Status-For $ab.Code ($above -lt 1.1 -and $below -gt 1.3)) 'mask edge at the glTF alphaCutoff'
        }
    }

    # A whole board reflected in x (every instance det < 0) renders as the reflected image: cutout, blended and glass.
    foreach ($b in @(@{ Scene = 'khronos_AlphaBlendModeTest'; Cam = '0,1.7977,5.1363,0,0.05,0,14'; What = 'cutout + blend' },
                     @{ Scene = 'khronos_TransmissionRoughnessTest'; Cam = '0,0,3.23198,0,0,0,30'; What = 'closed glass' })) {
        $mirrored = "$Out\$($b.Scene)_mirrored.luth"
        & python (Join-Path $PSScriptRoot 'mirror_board.py') make (Join-Path $sceneDir "$($b.Scene).luth") $mirrored
        $margs = $mw + @('--hdr-exposed', '--set', 'harness.sun=0', '--set', 'renderMode=0', '--frames', '48', '--camera', $b.Cam)
        $fo = "$Out\mat_$($b.Scene)_original.pfm"; $fm = "$Out\mat_$($b.Scene)_mirrored.pfm"
        $c1 = Invoke-Shot (@($Project, '--scene', (Join-Path $sceneDir "$($b.Scene).luth")) + $margs + @('--hdr', $fo)) "$Out\mat_$($b.Scene)_original.log"
        $c2 = Invoke-Shot (@($Project, '--scene', $mirrored) + $margs + @('--hdr', $fm)) "$Out\mat_$($b.Scene)_mirrored.log"
        $code = [math]::Max($c1, $c2); $diff = 1.0
        if ((Test-Path $fo) -and (Test-Path $fm)) { $diff = ((& python (Join-Path $PSScriptRoot 'mirror_board.py') compare $fo $fm) | ConvertFrom-Json).meanBlockDiff }
        Add-Row 'materials' "mirrored board, $($b.What) (raster)" 'mean block difference' ([math]::Round($diff, 4)) '<=0.05' (Status-For $code ($diff -le 0.05)) 'large = a pass ignores the winding flip'
    }

    # The normal-mapped board under its directional light alone: green in the map tilts along the bitangent, which must
    # reflect with the instance. Raster and rays share that sign, so only the reflected original can show an error.
    $nm = "$Out\khronos_NormalTangentMirrorTest_mirrored.luth"
    & python (Join-Path $PSScriptRoot 'mirror_board.py') make (Join-Path $sceneDir 'khronos_NormalTangentMirrorTest.luth') $nm
    foreach ($mode in 'raster', 'pt') {
        $margs = $mw + $cam + @('--hdr-exposed', '--set', 'harness.sky=0') + $bt[$mode]
        $fo = "$Out\mat_bitangent_original_$mode.pfm"; $fm = "$Out\mat_bitangent_mirrored_$mode.pfm"
        $c1 = Invoke-Shot (@($Project, '--scene', (Join-Path $sceneDir 'khronos_NormalTangentMirrorTest.luth')) + $margs + @('--hdr', $fo)) "$Out\mat_bitangent_original_$mode.log"
        $c2 = Invoke-Shot (@($Project, '--scene', $nm) + $margs + @('--hdr', $fm)) "$Out\mat_bitangent_mirrored_$mode.log"
        $code = [math]::Max($c1, $c2); $diff = 1.0
        if ((Test-Path $fo) -and (Test-Path $fm)) { $diff = ((& python (Join-Path $PSScriptRoot 'mirror_board.py') compare $fo $fm) | ConvertFrom-Json).meanBlockDiff }
        Add-Row 'materials' "mirrored board, normal map ($mode)" 'mean block difference' ([math]::Round($diff, 4)) '<=0.05' (Status-For $code ($diff -le 0.05)) 'large = the bitangent ignores a negative determinant'
    }

    # Feature boards lit by the uniform environment alone, so each gate is a ratio on the board or the furnace bound.
    $fc = @{ NegativeScaleTest = '0,0,18.14809,0,0,0,30'; VertexColorTest = '0,0,3.99525,0,0,0,30'; SpecularTest = '0,0,1.72318,0,0,0,30'
             TextureEncodingTest = '0,0,24.79584,0,0,0,30'; TransmissionThinwallTestGrid = '0,0,29.06013,0,0,0,30'
             TransmissionRoughnessTest = '0,0,3.23198,0,0,0,30'; AttenuationTest = '6.25847,8.34463,41.72316,0,0,0,30' }
    foreach ($mode in 'raster', 'pt') {
        $fx = @{}
        foreach ($m in $fc.Keys) { $fx[$m] = Shot-Mat "$($m)_$mode" "khronos_$m" (@('--hdr-exposed', '--camera', $fc[$m]) + $bt[$mode]) }

        # Mirrored instances (det < 0): a white sphere and a single-sided check plane match their unmirrored twins.
        $n = $fx['NegativeScaleTest']
        $s = Rgb $n.File @('0.731,0.603,0.02', '0.577,0.603,0.02', '0.501,0.343,0.018', '0.795,0.343,0.018')
        $r = (Lum $s[0]) / [math]::Max((Lum $s[1]), 1e-9)
        Add-Row 'materials' "mirrored sphere ($mode)" 'scale -1/scale 1 lum' ([math]::Round($r, 3)) '1+/-0.15' (Status-For $n.Code ([math]::Abs($r - 1) -le 0.15)) 'dark = the winding flip of a negative determinant is ignored'
        $d = [math]::Abs([math]::Log([math]::Max($s[2][1] / [math]::Max($s[2][0], 1e-9), 1e-9) / [math]::Max($s[3][1] / [math]::Max($s[3][0], 1e-9), 1e-9)))
        Add-Row 'materials' "mirrored plane ($mode)" '|ln G/R test - ln G/R pass|' ([math]::Round($d, 3)) '<0.25' (Status-For $n.Code ($d -lt 0.25)) 'red X = the wrong face was culled'

        if ($mode -eq 'raster') {
            $n = Shot-Mat 'NegativeScaleTest_obj' 'khronos_NegativeScaleTest' (@('--hdr-exposed', '--camera', $fc['NegativeScaleTest'], '--set', 'geometry.gpuDriven=false') + $bt['raster'])
            $s = Rgb $n.File @('0.731,0.603,0.02', '0.577,0.603,0.02')
            $r = (Lum $s[0]) / [math]::Max((Lum $s[1]), 1e-9)
            Add-Row 'materials' 'mirrored sphere (raster, per-object)' 'scale -1/scale 1 lum' ([math]::Round($r, 3)) '1+/-0.15' (Status-For $n.Code ([math]::Abs($r - 1) -le 0.15)) 'dark = the per-object loop ignores the winding flip'
        }

        # Vertex colour times texture: each test check matches its sample-pass check.
        $v = $fx['VertexColorTest']; $worst = 0.0
        foreach ($u in 0.308, 0.500, 0.708) {
            $s = Rgb $v.File @("$u,0.340,0.06", "$u,0.747,0.06")
            $worst = [math]::Max($worst, (Worst-Channel $s[0] $s[1]))
        }
        Add-Row 'materials' "vertex colour (VertexColorTest, $mode)" 'worst |test - pass| / peak' ([math]::Round($worst, 3)) '<0.1' (Status-For $v.Code ($worst -lt 0.1)) 'COLOR_0 multiplies the base colour'

        # Texture encoding: factor, plain, gAMA and ICC columns decode to one value per row.
        $c = $fx['TextureEncodingTest']; $worst = 0.0
        foreach ($y in 0.349, 0.575, 0.801) {
            $s = Rgb $c.File @("0.345,$y,0.05", "0.514,$y,0.05", "0.683,$y,0.05", "0.853,$y,0.05")
            for ($k = 1; $k -lt 4; $k++) { $worst = [math]::Max($worst, [math]::Abs((Lum $s[$k]) / [math]::Max((Lum $s[0]), 1e-9) - 1)) }
        }
        Add-Row 'materials' "texture encoding (TextureEncodingTest, $mode)" 'worst |texture/factor - 1|' ([math]::Round($worst, 3)) '<0.05' (Status-For $c.Code ($worst -lt 0.05)) 'sRGB colour, linear data, PNG gamma and ICC chunks ignored'

        # KHR_materials_specular factor 0 at IOR 1.5 reflects nothing (head on, black base).
        $p = $fx['SpecularTest']; $s = Rgb $p.File @('0.559,0.143,0.015', '0.917,0.143,0.015')
        $r = (Lum $s[0]) / [math]::Max((Lum $s[1]), 1e-9)
        Add-Row 'materials' "specular factor 0 (SpecularTest, $mode)" 'factor 0/factor 1 lum' ([math]::Round($r, 3)) '<0.05' (Status-For $p.Code ($r -lt 0.05)) '1 = specularFactor 0 dropped by the importer'

        # Specular colours above 1 lift F0: 25 x 0.04 = 1, so the black tile mirrors the whole furnace.
        $s = Rgb $p.File @('0.917,0.857,0.015', '0.828,0.857,0.015')
        $r = Lum $s[0]; $r2 = Lum $s[1]
        Add-Row 'materials' "specular colour 25 (SpecularTest, $mode)" 'tile/furnace lum' ([math]::Round($r, 3)) '1+/-0.05' (Status-For $p.Code ([math]::Abs($r - 1) -le 0.05)) '0.04 = the colour was clamped to 1'
        Add-Row 'materials' "specular colour 13.3 (SpecularTest, $mode)" 'tile/furnace lum' ([math]::Round($r2, 3)) '0.531+/-0.05' (Status-For $p.Code ([math]::Abs($r2 - 0.531) -le 0.05)) '13.276 x 0.04'

        # Glass: passive spheres never exceed the radiance of a unit furnace, and an IOR 1 volume is invisible.
        $g = $fx['TransmissionThinwallTestGrid']
        $s = Rgb $g.File @('0.527,0.496,0.06', '0.633,0.496,0.06', '0.740,0.496,0.06', '0.848,0.496,0.06', '0.420,0.638,0.04', '0.420,0.496,0.04')
        $hi = ($s[0..3] | ForEach-Object { Lum $_ } | Measure-Object -Maximum).Maximum
        Add-Row 'materials' "thin-walled sphere energy ($mode)" 'max sphere mean / furnace' ([math]::Round($hi, 3)) '<=1' (Status-For $g.Code ($hi -le 1)) 'above 1 = the sheet creates energy when hit from behind'
        $r = (Lum $s[4]) / [math]::Max((Lum $s[5]), 1e-9)
        Add-Row 'materials' "IOR 1 volume ($mode)" 'volume/thin-wall lum' ([math]::Round($r, 3)) '1+/-0.3' (Status-For $g.Code ([math]::Abs($r - 1) -le 0.3)) '0 = the straight crossing has no half-vector'

        # Base colour tints a transmissive volume: the 1.5 glass tile (0.5, 0.7, 0.9) over the neutral board.
        $t2 = $fx['TransmissionRoughnessTest']; $s = Rgb $t2.File @('0.49,0.500,0.015', '0.150,0.500,0.04')
        $r = ($s[0][2] / [math]::Max($s[0][0], 1e-9)) / [math]::Max($s[1][2] / [math]::Max($s[1][0], 1e-9), 1e-9)
        Add-Row 'materials' "volume glass tint (TransmissionRoughnessTest, $mode)" 'tile B/R over board B/R' ([math]::Round($r, 3)) '>1.4' (Status-For $t2.Code ($r -gt 1.4)) '1 = base colour ignored by closed glass (0.9/0.5 = 1.8)'

        # Beer-Lambert: a 2 m block shows its sample quad (base colour = attenuationColor ^ 2), and a node-scaled 1 m
        # block equals the modelled 2 m one. The two quads are lit differently, so the path tracer itself reads 0.089.
        $a = $fx['AttenuationTest']; $s = Rgb $a.File @('0.703,0.240,0.030', '0.703,0.385,0.030', '0.697,0.652,0.030')
        $d = Worst-Channel $s[1] $s[0]
        Add-Row 'materials' "volume attenuation (AttenuationTest, $mode)" 'worst |block - sample| / peak' ([math]::Round($d, 3)) '<0.1' (Status-For $a.Code ($d -lt 0.1)) 'attenuationColor ^ (distance / attenuationDistance)'
        $r = (Lum $s[2]) / [math]::Max((Lum $s[1]), 1e-9)
        Add-Row 'materials' "volume node scale (AttenuationTest, $mode)" 'scaled/modelled lum' ([math]::Round($r, 3)) '1+/-0.1' (Status-For $a.Code ([math]::Abs($r - 1) -le 0.1)) 'thickness follows the node scale'
    }

    # Emissive map through the second UV set (make_uv_set_fixture.py): the probe glows like the control.
    foreach ($mode in 'raster', 'pt') {
        $b = Shot-Mat "uvset_$mode" 'qa_uv_set' (@('--set', 'harness.sky=0', '--set', 'harness.sun=0') + $bt[$mode])
        $s = Rgb $b.File @('0.294,0.5,0.1', '0.706,0.5,0.1')
        $r = (Lum $s[1]) / [math]::Max((Lum $s[0]), 1e-9)
        Add-Row 'materials' "emissive map on UV1 ($mode)" 'probe/control lum' ([math]::Round($r, 3)) '1+/-0.02' (Status-For $b.Code ([math]::Abs($r - 1) -le 0.02)) '0 = the emissive decode ignores the UV set'
    }

    # Blend coverage, closed form: a black blended panel passes (1 - alpha) of an emissive backdrop in both tiers.
    foreach ($mode in 'raster', 'pt') {
        $b = Shot-Mat "blend_$mode" 'qa_blend_coverage' (@('--set', 'harness.sky=0', '--set', 'harness.sun=0') + $bt[$mode])
        $s = Rgb $b.File @('0.294,0.5,0.1', '0.706,0.5,0.1', '0.5,0.15,0.08')
        $bg = [math]::Max((Lum $s[2]), 1e-9)
        foreach ($a in @(@{ A = 0.3; I = 0 }, @{ A = 0.7; I = 1 })) {
            $v = (Lum $s[$a.I]) / $bg
            Add-Row 'materials' ("blend alpha {0} ({1})" -f $a.A, $mode) 'transmitted/backdrop' ([math]::Round($v, 4)) ('{0}+/-0.02' -f (1 - $a.A)) (Status-For $b.Code ([math]::Abs($v - (1 - $a.A)) -le 0.02)) '0 = blended surface rendered opaque'
        }
    }
}

# ---- Reference scenes ----
# ---- Participating media (make_fog_fixtures.py) ----
# Closed form first (transmittance, sun single scatter, furnace), then raster against the path tracer where no closed
# form exists (cutout shafts), the sealed-room black test, and a scene. Every fixture runs with --fog on; the path
# tracer side of a single-scatter gate runs with maxBounces 1 (a medium collision is a bounce).
if ($Suites -contains 'glass') {
    # Coloured shadow transmittance (make_glass_fixtures.py): floor under the glass over the open floor beside it, per
    # channel, against the closed form; raster (sun mask) and path tracer (NEE, one bounce, unclamped).
    $gfx = Get-Content (Join-Path $PSScriptRoot 'fixtures\qa_glass_rois.json') -Raw | ConvertFrom-Json
    # Expected values as double: the JSON reader yields decimals, and a lost run's NaN does not convert to one.
    function Glass-Ratio([string] $pfm, $roi, [string] $key) {
        $l = Roi-Lum $pfm @((($roi.$key) -join ','), (($roi.open) -join ','))
        return @(0, 1, 2 | ForEach-Object { $l[0].meanRgb[$_] / [math]::Max($l[1].meanRgb[$_], 1e-12) })
    }
    $raster = @('--width', '320', '--height', '240', '--set', 'renderMode=0', '--set', 'harness.sky=0',
                '--set', 'restirGi.enabled=0', '--set', 'reflections.enabled=0', '--set', 'postProcess.taaEnabled=0',
                '--frames', '16')
    $pt = @('--width', '320', '--height', '240', '--set', 'harness.sky=0', '--set', 'pathTrace.maxBounces=1',
            '--set', 'pathTrace.fireflyClamp=0', '--reference', '--frames', '4', '--spp', '64')
    foreach ($name in 'qa_glass_slab', 'qa_glass_slab_oblique', 'qa_glass_slab_tint', 'qa_glass_pane', 'qa_glass_pane_oblique', 'qa_glass_pane_closed') {
        $exp = [double[]]$gfx.expected.$name; $roi = $gfx.rois.$name
        foreach ($mode in 'raster', 'pt') {
            if ($mode -eq 'pt' -and $name -eq 'qa_glass_pane_closed') { continue }
            $f = "$Out\$name.$mode.pfm"
            $args_ = if ($mode -eq 'raster') { $raster } else { $pt }
            $c = Invoke-Shot (@($Project, '--scene', (Join-Path $sceneDir "$name.luth")) + $args_ + @('--hdr', $f)) "$Out\$name.$mode.log"
            $r = Glass-Ratio $f $roi 'under'
            $worst = [math]::Max([math]::Max([math]::Abs($r[0] / $exp[0] - 1), [math]::Abs($r[1] / $exp[1] - 1)), [math]::Abs($r[2] / $exp[2] - 1))
            $note = "rgb {0:N3} {1:N3} {2:N3} vs {3:N3} {4:N3} {5:N3}" -f $r[0], $r[1], $r[2], $exp[0], $exp[1], $exp[2]
            if ($name -eq 'qa_glass_pane_closed') {
                # Negative control: an open quad marked closed glass must NOT pass for the thin pane.
                Add-Row 'glass' "$name.$mode" 'worst channel error (control)' ([math]::Round($worst, 4)) '>0.10 (caught)' (Status-For $c ($worst -gt 0.10)) $note
            } else {
                Add-Row 'glass' "$name.$mode" 'worst channel error vs closed form' ([math]::Round($worst, 4)) '<=0.02' (Status-For $c ($worst -le 0.02)) $note
            }
        }
    }

    # Closed glass whose shadow rays leave through a face at another angle (qa_glass_cube): the same cube low and high
    # over the floor. The shadow may not depend on the distance to the glass, and matches the straight-ray model.
    $croi = $gfx.rois.qa_glass_cube
    foreach ($mode in 'raster', 'pt') {
        $f = "$Out\qa_glass_cube.$mode.pfm"
        $args_ = if ($mode -eq 'raster') { $raster } else { $pt }
        $c = Invoke-Shot (@($Project, '--scene', (Join-Path $sceneDir 'qa_glass_cube.luth')) + $args_ + @('--hdr', $f)) "$Out\qa_glass_cube.$mode.log"
        foreach ($band in 'A', 'C') {
            $tn = Glass-Ratio $f $croi "${band}_near"; $tf = Glass-Ratio $f $croi "${band}_far"
            $drift = [math]::Max([math]::Max([math]::Abs($tf[0] / $tn[0] - 1), [math]::Abs($tf[1] / $tn[1] - 1)), [math]::Abs($tf[2] / $tn[2] - 1))
            $note = "near {0:N3} {1:N3} {2:N3} far {3:N3} {4:N3} {5:N3}" -f $tn[0], $tn[1], $tn[2], $tf[0], $tf[1], $tf[2]
            Add-Row 'glass' "qa_glass_cube.$band.$mode" 'far / near, worst channel' ([math]::Round($drift, 4)) '<=0.02' (Status-For $c ($drift -le 0.02)) $note
            foreach ($h in @(@('near', $tn), @('far', $tf))) {
                $exp = [double[]]$gfx.expected."qa_glass_cube_${band}_$($h[0])"; $r = $h[1]
                $worst = [math]::Max([math]::Max([math]::Abs($r[0] / $exp[0] - 1), [math]::Abs($r[1] / $exp[1] - 1)), [math]::Abs($r[2] / $exp[2] - 1))
                # Raster sits ~3% off the model at both heights alike (its shadow, not the chord); the drift row gates.
                $tol = if ($mode -eq 'pt') { 0.02 } else { 0.04 }
                Add-Row 'glass' "qa_glass_cube.$band.$($h[0]).$mode" 'worst channel error vs model' ([math]::Round($worst, 4)) "<=$tol" (Status-For $c ($worst -le $tol))
            }
        }
    }

    # Seen through glass: an emissive backdrop behind a thin pane and behind a closed block (authored opaque render mode
    # and a wrong thickness: the transmission route and the measured chord are what pass), raster and path tracer.
    $vpt = @('--width', '320', '--height', '240', '--set', 'harness.sky=0', '--set', 'pathTrace.maxBounces=6',
             '--set', 'pathTrace.fireflyClamp=0', '--reference', '--frames', '4', '--spp', '128')
    # The fog row is the block in an absorbing medium: light the walls reflect is fogged like the straight view.
    $fogSet = @('--fog', 'on', '--set', 'scene:environment.fog.enabled=true', '--set', 'scene:environment.fog.extinction=0.15',
                '--set', 'scene:environment.fog.falloff=0', '--set', 'scene:environment.fog.baseHeight=-50')
    foreach ($name in 'qa_glass_view_pane', 'qa_glass_view_block', 'qa_glass_view_block_tint', 'qa_glass_view_block_fog') {
        $fogged = $name -like '*_fog'; $tol = if ($fogged) { 0.04 } else { 0.02 }
        $exp = [double[]]$gfx.expected.$name; $roi = $gfx.rois.$name; $cv = 0
        # One sheet is exact in the sorted mode too.
        $modes = if ($name -eq 'qa_glass_view_pane') { 'raster', 'sorted', 'pt' } else { 'raster', 'pt' }
        foreach ($mode in $modes) {
            $f = "$Out\$name.$mode.pfm"
            $args_ = if ($mode -eq 'raster') { $raster } elseif ($mode -eq 'sorted') { $raster + @('--set', 'transparency.mode=0') } else { $vpt }
            if ($fogged) { $args_ += $fogSet + @('--set', 'scene:environment.fog.albedo=[0,0,0]') }
            $c = Invoke-Shot (@($Project, '--scene', (Join-Path $sceneDir "$($name -replace '_fog$', '').luth")) + $args_ + @('--hdr', $f)) "$Out\$name.$mode.log"
            $cv = [math]::Max($cv, $c)
            $r = Glass-Ratio $f $roi 'under'
            $worst = [math]::Max([math]::Max([math]::Abs($r[0] / $exp[0] - 1), [math]::Abs($r[1] / $exp[1] - 1)), [math]::Abs($r[2] / $exp[2] - 1))
            $note = "rgb {0:N3} {1:N3} {2:N3} vs {3:N3} {4:N3} {5:N3}" -f $r[0], $r[1], $r[2], $exp[0], $exp[1], $exp[2]
            if ($fogged -and $mode -eq 'raster') {
                # The backdrop was fogged before the glass was drawn, the block's own length included: about 8% low here.
                Add-Row 'glass' "$name.$mode" 'worst channel error (record)' ([math]::Round($worst, 4)) 'record' (Status-For $c $true) $note
            } else {
                Add-Row 'glass' "$name.$mode" 'worst channel error vs closed form' ([math]::Round($worst, 4)) "<=$tol" (Status-For $c ($worst -le $tol)) $note
            }
            if ($roi.tir) {
                # Total reflection inside the block: black = the path ends at the wall.
                $expT = [double[]]$gfx.expected."${name}_tir"; $r = Glass-Ratio $f $roi 'tir'; $tolT = [math]::Max($tol, 0.03)
                $worst = (0..2 | ForEach-Object { [math]::Abs($r[$_] / $expT[$_] - 1) } | Measure-Object -Maximum).Maximum
                Add-Row 'glass' "$name.tir.$mode" 'worst channel error vs closed form' ([math]::Round($worst, 4)) "<=$tolT" (Status-For $c ($worst -le $tolT)) ("rgb {0:N3} {1:N3} {2:N3} vs {3:N3} {4:N3} {5:N3}" -f $r[0], $r[1], $r[2], $expT[0], $expT[1], $expT[2])
            }
        }
        $j = Hdr-Compare "$Out\$name.raster.pfm" "$Out\$name.pt.pfm"
        Add-Row 'glass' "${name}: raster vs PT" 'relMSE (record)' ([math]::Round($j.relMSE, 5)) 'record' (Status-For $cv $true) ("lumRatio {0:N4}" -f $j.lumRatio)
    }

    # Glass behind glass: a pane in front of a second pane and in front of the closed block, each the product of two closed
    # forms. Both transparency modes: the sorted blend passes one grey share and reads the opaque copy for the rest, so the
    # tint of a second pane is only approximate there (record).
    $sroi = $gfx.rois.qa_glass_stack
    foreach ($v in @(@{ Mode = 'raster'; Set = $raster }, @{ Mode = 'sorted'; Set = $raster + @('--set', 'transparency.mode=0') },
                     @{ Mode = 'pt'; Set = $vpt })) {
        $mode = $v.Mode; $f = "$Out\qa_glass_stack.$mode.pfm"
        $c = Invoke-Shot (@($Project, '--scene', (Join-Path $sceneDir 'qa_glass_stack.luth')) + $v.Set + @('--hdr', $f)) "$Out\qa_glass_stack.$mode.log"
        foreach ($g in 'panes', 'block') {
            $exp = [double[]]$gfx.expected."qa_glass_stack_$g"; $r = Glass-Ratio $f $sroi $g
            $worst = (0..2 | ForEach-Object { [math]::Abs($r[$_] / $exp[$_] - 1) } | Measure-Object -Maximum).Maximum
            $note = "rgb {0:N3} {1:N3} {2:N3} vs {3:N3} {4:N3} {5:N3}" -f $r[0], $r[1], $r[2], $exp[0], $exp[1], $exp[2]
            if ($mode -eq 'sorted') { Add-Row 'glass' "qa_glass_stack.$g.$mode" 'worst channel error (record)' ([math]::Round($worst, 4)) 'record' (Status-For $c $true) $note }
            else { Add-Row 'glass' "qa_glass_stack.$g.$mode" 'worst channel error vs closed form' ([math]::Round($worst, 4)) '<=0.02' (Status-For $c ($worst -le 0.02)) $note }
        }
    }

    # Light a pane scatters from an emitter outside the view. The emitter's own light may not depend on its cache entry:
    # minSamples above any count leaves every entry untrusted.
    $lroi = ($gfx.rois.qa_glass_lamp.pane) -join ','
    $lamp = @($Project, '--scene', (Join-Path $sceneDir 'qa_glass_lamp.luth'))
    $fp = "$Out\qa_glass_lamp.pt.pfm"
    $cp = Invoke-Shot ($lamp + $vpt + @('--spp', '1024', '--hdr', $fp)) "$Out\qa_glass_lamp.pt.log"
    $ref = (Roi-Lum $fp @($lroi))[0].meanRgb
    foreach ($v in @(@{ Mode = 'raster'; Set = @() }, @{ Mode = 'untrusted'; Set = @('--set', 'radianceCache.minSamples=65535') })) {
        $mode = $v.Mode; $f = "$Out\qa_glass_lamp.$mode.pfm"
        $c = Invoke-Shot ($lamp + $raster + $v.Set + @('--hdr', $f)) "$Out\qa_glass_lamp.$mode.log"
        $r = (Roi-Lum $f @($lroi))[0].meanRgb
        $worst = (0..2 | ForEach-Object { [math]::Abs($r[$_] / $ref[$_] - 1) } | Measure-Object -Maximum).Maximum
        Add-Row 'glass' "qa_glass_lamp.$mode" 'raster / PT, worst channel error' ([math]::Round($worst, 4)) '<=0.05' (Status-For ([math]::Max($c, $cp)) ($worst -le 0.05)) ("rgb {0:N4} {1:N4} {2:N4} vs {3:N4} {4:N4} {5:N4}" -f $r[0], $r[1], $r[2], $ref[0], $ref[1], $ref[2])
    }

    # Seen through glass in a mirror: the reflection ray goes on behind the glass, where a sky tap would be black here.
    $mroi = $gfx.rois.qa_glass_mirror
    # Path tracer: the pane with light sampling (MIS across a straight sheet), the slab by BSDF sampling alone, since
    # light sampling owns an emitter behind closed glass and almost never hits a mirror's lobe.
    foreach ($v in @(@{ Mode = 'raster';  Glass = @('pane', 'slab'); Set = $raster + @('--set', 'reflections.enabled=1') },
                     @{ Mode = 'pt';      Glass = @('pane');         Set = $vpt },
                     @{ Mode = 'pt-bsdf'; Glass = @('slab');         Set = $vpt + @('--set', 'pathTrace.nee=0') })) {
        $mode = $v.Mode; $f = "$Out\qa_glass_mirror.$mode.pfm"
        $c = Invoke-Shot (@($Project, '--scene', (Join-Path $sceneDir 'qa_glass_mirror.luth')) + $v.Set + @('--hdr', $f)) "$Out\qa_glass_mirror.$mode.log"
        foreach ($g in $v.Glass) {
            $exp = [double[]]$gfx.expected."qa_glass_mirror_$g"; $r = Glass-Ratio $f $mroi $g
            $worst = (0..2 | ForEach-Object { [math]::Abs($r[$_] / $exp[$_] - 1) } | Measure-Object -Maximum).Maximum
            Add-Row 'glass' "qa_glass_mirror.$g.$mode" 'worst channel error vs closed form' ([math]::Round($worst, 4)) '<=0.03' (Status-For $c ($worst -le 0.03)) ("rgb {0:N3} {1:N3} {2:N3} vs {3:N3} {4:N3} {5:N3}" -f $r[0], $r[1], $r[2], $exp[0], $exp[1], $exp[2])
        }
    }

    # Independent estimator: a large emissive panel over a slab and a pane, black sky. Next-event estimation (the
    # shadow-ray transmittance) against BSDF sampling alone (real refraction, Fresnel and Beer), per ROI and channel.
    $panel = @($Project, '--scene', (Join-Path $sceneDir 'qa_glass_panel.luth'), '--width', '320', '--height', '240',
               '--set', 'harness.sky=0', '--set', 'pathTrace.maxBounces=8', '--set', 'pathTrace.rrStartDepth=8',
               '--set', 'pathTrace.fireflyClamp=0', '--reference', '--frames', '4', '--spp', '1024')
    $pn = "$Out\qa_glass_panel.nee.pfm"; $pb = "$Out\qa_glass_panel.bsdf.pfm"
    $c1 = Invoke-Shot ($panel + @('--hdr', $pn)) "$Out\qa_glass_panel.nee.log"
    $c2 = Invoke-Shot ($panel + @('--set', 'pathTrace.nee=0', '--hdr', $pb)) "$Out\qa_glass_panel.bsdf.log"
    $proi = $gfx.rois.qa_glass_panel
    foreach ($k in 'slab', 'pane', 'open') {
        $a = (Roi-Lum $pn @(($proi.$k) -join ','))[0].meanRgb
        $b = (Roi-Lum $pb @(($proi.$k) -join ','))[0].meanRgb
        $worst = [math]::Max([math]::Max([math]::Abs($a[0] / $b[0] - 1), [math]::Abs($a[1] / $b[1] - 1)), [math]::Abs($a[2] / $b[2] - 1))
        Add-Row 'glass' "qa_glass_panel.$k" 'NEE / BSDF-only, worst channel' ([math]::Round($worst, 4)) '<=0.02' (Status-For ([math]::Max($c1, $c2)) ($worst -le 0.02))
    }

    # Indirect light through glass: what a GI ray that meets glass brings back from behind it. An infinite pane or slab
    # over the floor has a closed form, read on the raw GI (the floor's own specular takes untinted sky); a block (side
    # walls reflect totally) and a lit ceiling go against the path tracer, undenoised because the GI filter loses energy.
    $giArgs = @('--set', 'renderMode=0', '--set', 'postProcess.taaEnabled=0', '--set', 'svgfGi.enabled=0', '--set', 'restirGi.boilingStrength=0',
                '--frames', '64')
    $giPt   = @('--set', 'pathTrace.maxBounces=16', '--set', 'pathTrace.fireflyClamp=0', '--reference', '--frames', '4', '--spp', '512')
    function Shot-Gi([string] $name, [string] $tag, [string[]] $extra) {
        $f = "$Out\qa_glass_gi_$name.$tag.pfm"
        $light = if ($name -eq 'ceiling') { @('--set', 'harness.sky=0') } else { @('--env', $uniformEnv) }
        $args_ = if ($tag -eq 'pt') { $giPt } else { $giArgs + @('--sequence', "$Out\qa_glass_gi_$name.$tag.json") }
        $c = Invoke-Shot (@($Project, '--scene', (Join-Path $sceneDir "qa_glass_gi_$name.luth"), '--width', '320', '--height', '240') +
                          $light + $args_ + $extra + @('--hdr', $f)) "$Out\qa_glass_gi_$name.$tag.log"
        return @{ File = $f; Code = $c }
    }
    $groi = ($gfx.rois.qa_glass_gi_open.floor) -join ','
    foreach ($mode in 'raster', 'pt') {
        $extra = @(if ($mode -ne 'pt') { '--shade', '18', '--seq-frames', '128' })
        $open = Shot-Gi 'open' $mode $extra; $o = (Roi-Lum $open.File @($groi))[0].meanRgb
        foreach ($name in 'pane', 'slab') {
            $exp = [double[]]$gfx.expected."qa_glass_gi_$name"
            $g = Shot-Gi $name $mode $extra; $a = (Roi-Lum $g.File @($groi))[0].meanRgb
            $r = @(0..2 | ForEach-Object { $a[$_] / [math]::Max($o[$_], 1e-12) })
            $worst = (0..2 | ForEach-Object { [math]::Abs($r[$_] / $exp[$_] - 1) } | Measure-Object -Maximum).Maximum
            Add-Row 'glass' "qa_glass_gi_$name.$mode" 'worst channel error vs closed form' ([math]::Round($worst, 4)) '<=0.02' (Status-For ([math]::Max($g.Code, $open.Code)) ($worst -le 0.02)) ("rgb {0:N3} {1:N3} {2:N3} vs {3:N3} {4:N3} {5:N3}" -f $r[0], $r[1], $r[2], $exp[0], $exp[1], $exp[2])
        }
    }
    # Reuse hands a neighbour the radiance a block sent towards another pixel, so it shifts light a few percent near one.
    $noReuse = @('--set', 'restirGi.spatialNeighbours=0', '--set', 'restirGi.temporalMCap=0', '--seq-frames', '512')
    foreach ($v in @(@{ Name = 'block';   Tag = 'noreuse'; Set = $noReuse;                Tol = 0.04; Rois = @('front', 'side') },
                     @{ Name = 'block';   Tag = 'reuse';   Set = @('--seq-frames', '128'); Tol = 0.08; Rois = @('front', 'side') },
                     @{ Name = 'ceiling'; Tag = 'reuse';   Set = @('--seq-frames', '128'); Tol = 0.05; Rois = @('floor') })) {
        if ($v.Tag -eq 'noreuse' -or $v.Name -eq 'ceiling') { $ref = Shot-Gi $v.Name 'pt' @() }
        $g = Shot-Gi $v.Name $v.Tag $v.Set
        foreach ($k in $v.Rois) {
            $kroi = ($gfx.rois."qa_glass_gi_$($v.Name)".$k) -join ','
            $a = (Roi-Lum $g.File @($kroi))[0].meanRgb; $b = (Roi-Lum $ref.File @($kroi))[0].meanRgb
            $r = @(0..2 | ForEach-Object { $a[$_] / [math]::Max($b[$_], 1e-12) })
            $worst = ($r | ForEach-Object { [math]::Abs($_ - 1) } | Measure-Object -Maximum).Maximum
            Add-Row 'glass' "qa_glass_gi_$($v.Name).$k.$($v.Tag)" 'raster / PT, worst channel error' ([math]::Round($worst, 4)) "<=$($v.Tol)" (Status-For ([math]::Max($g.Code, $ref.Code)) ($worst -le $v.Tol)) ("rgb ratio {0:N3} {1:N3} {2:N3}" -f $r[0], $r[1], $r[2])
        }
    }

    # White furnace: lossless glass spheres under a unit sky vanish whatever the IOR and the roughness. The path tracer
    # gates every sphere, raster its worst one, also in a lossless fog (albedo 1), which vanishes under that sky too.
    foreach ($name in 'qa_glass_furnace_closed', 'qa_glass_furnace_thin') {
        $keys = @($gfx.rois.$name.PSObject.Properties.Name)
        foreach ($mode in 'pt', 'raster', 'sorted', 'raster_fog') {
            $f = "$Out\$name.$mode.pfm"
            $args_ = if ($mode -ne 'pt') { @('--set', 'renderMode=0', '--frames', '64') } else { @('--reference', '--frames', '4', '--spp', "$Spp") }
            if ($mode -eq 'sorted') { $args_ += @('--set', 'transparency.mode=0') }
            if ($mode -eq 'raster_fog') { $args_ += $fogSet + @('--set', 'scene:environment.fog.albedo=[1,1,1]', '--set', 'scene:environment.fog.anisotropy=0') }
            $c = Invoke-Shot (@($Project, '--scene', (Join-Path $sceneDir "$name.luth"), '--width', '320', '--height', '240',
                                '--env', $uniformEnv) + $args_ + @('--hdr', $f)) "$Out\$name.$mode.log"
            $l = @(Roi-Lum $f @($keys | ForEach-Object { $gfx.rois.$name.$_ -join ',' }))
            if ($mode -ne 'pt') {
                $tol = if ($mode -eq 'raster_fog') { 0.05 } else { 0.01 }
                $w = ($l | ForEach-Object { [math]::Abs($_.meanLum - 1) } | Measure-Object -Maximum).Maximum
                Add-Row 'glass' "$name.$mode" 'worst |sphere / sky - 1|' ([math]::Round($w, 4)) "<=$tol" (Status-For $c ($w -le $tol)) (($l | ForEach-Object { '{0:N3}' -f $_.meanLum }) -join ' ')
                continue
            }
            for ($k = 0; $k -lt $keys.Count; $k++) {
                $v = $l[$k].meanLum
                Add-Row 'glass' "$name.$($keys[$k]).pt" 'sphere / sky' ([math]::Round($v, 4)) '1+/-0.02' (Status-For $c ([math]::Abs($v - 1) -le 0.02)) 'above 1 = created energy, below 1 = lost energy'
            }
        }
    }

    # Rough glass against Cycles (make_rough_glass_reference.py): the furnace passes for any self-consistent lobe, the same
    # white spheres under an uneven sky do not. Each sphere's disc and four spots on it, every channel, over Cycles' own
    # furnace. That factor is a region mean, so the spots get the wider tolerance.
    $cyc = Get-Content (Join-Path $PSScriptRoot 'fixtures\rough_glass_cycles.json') -Raw | ConvertFrom-Json
    $keys = @($cyc.PSObject.Properties.Name); $f = "$Out\qa_glass_rough.pt.pfm"
    $c = Invoke-Shot @($Project, '--scene', (Join-Path $sceneDir 'qa_glass_furnace_closed.luth'), '--width', '320', '--height', '240',
                       '--env', (Join-Path $PSScriptRoot 'fixtures\qa_studio_env.hdr'), '--hdr-exposed', '--reference',
                       '--frames', '8', '--spp', '1024', '--hdr', $f) "$Out\qa_glass_rough.pt.log"
    $l = if (Test-Path $f) { @(Roi-Lum $f @($keys | ForEach-Object { $cyc.$_.roi })) } else { @() }
    foreach ($part in 'disc', 'spots') {
        $worst = 0.0; $at = ''
        for ($k = 0; $k -lt $l.Count; $k++) {
            if (($keys[$k] -like '*_disc') -ne ($part -eq 'disc')) { continue }
            for ($ch = 0; $ch -lt 3; $ch++) {
                $e = [math]::Abs($l[$k].meanRgb[$ch] / $cyc.($keys[$k]).rgb[$ch] - 1)
                if ($e -gt $worst) { $worst = $e; $at = $keys[$k] }
            }
        }
        $tol = if ($part -eq 'disc') { 0.03 } else { 0.10 }
        Add-Row 'glass' "rough closed glass, $part (pt)" 'worst |PT / Cycles - 1|' ([math]::Round($worst, 4)) "<=$tol" (Status-For $c ($l.Count -gt 0 -and $worst -le $tol)) $at
    }

    # ReSTIR DI through a pane: the raw estimator (time-averaged) against the exhaustive loop, both tinted.
    $gp = @($Project, '--scene', (Join-Path $sceneDir 'qa_glass_point.luth'), '--width', '320', '--height', '240',
            '--set', 'renderMode=0', '--set', 'harness.sky=0', '--set', 'reflections.enabled=0',
            '--set', 'restirGi.enabled=0', '--set', 'postProcess.taaEnabled=0')
    $gl = "$Out\qa_glass_point.loop.pfm"
    $c1 = Invoke-Shot ($gp + @('--set', 'restirDi.enabled=0', '--frames', '16', '--hdr', $gl)) "$Out\qa_glass_point.loop.log"
    $e = Invoke-DiSeeds ($gp + @('--set', 'restirDi.halfResolution=0', '--set', 'svgfDi.enabled=0', '--set', 'svgfDiSpec.enabled=0',
                                 '--set', 'restirDi.diSpecClamp=0', '--set', 'restirDi.boilingStrength=0', '--frames', '16')) $gl "$Out\qa_glass_point"
    if ($e) { Add-Row 'glass' 'qa_glass_point: DI estimator vs loop' "meanLumRatio, mean of $($e.N) seeds" ([math]::Round($e.Mean, 4)) '1+/-0.01, seed sd<=0.015' (Status-For ([math]::Max($c1, $e.Code)) ([math]::Abs($e.Mean - 1) -le 0.01 -and $e.Sd -le 0.015)) ("sd {0:N4}, relMSE {1:N6}" -f $e.Sd, $e.RelMSE) }
    else    { Add-Row 'glass' 'qa_glass_point: DI estimator vs loop' 'meanLumRatio' $null '1+/-0.01' 'VOID(no metrics)' }
}

if ($Suites -contains 'area') {
    # Rect and disk lights (make_area_fixtures.py): floor radiance under a 1-nit one-sided emitter, camera straight
    # down. The path tracer against the exact polygon form factor; ReSTIR DI (raw, time-averaged) and the LTC light
    # loop against the path tracer, which carries the floor's own BSDF terms the form factor leaves out. ReSTIR is
    # gated without spatial reuse (the area sampling itself); the default chain is recorded with a 5% guard: chained
    # temporal + spatial reuse reads 1-3% off under large close emitters, sphere lights included.
    $afx = Get-Content (Join-Path $PSScriptRoot 'fixtures\qa_area_rois.json') -Raw | ConvertFrom-Json
    $araster = @('--width', '320', '--height', '240', '--set', 'renderMode=0', '--set', 'harness.sky=0',
                 '--set', 'restirGi.enabled=0', '--set', 'reflections.enabled=0', '--set', 'postProcess.taaEnabled=0')
    $aest = $araster + @('--set', 'restirDi.halfResolution=0', '--set', 'svgfDi.enabled=0', '--set', 'svgfDiSpec.enabled=0',
                         '--set', 'restirDi.diSpecClamp=0', '--set', 'restirDi.boilingStrength=0', '--frames', '16',
                         '--seq-frames', '64')
    $aloop = $araster + @('--set', 'restirDi.enabled=0', '--frames', '8')
    $apt = @('--width', '320', '--height', '240', '--set', 'harness.sky=0', '--set', 'pathTrace.maxBounces=1',
             '--set', 'pathTrace.fireflyClamp=0', '--reference', '--frames', '4', '--spp', '256')
    foreach ($name in 'qa_area_rect', 'qa_area_disk', 'qa_area_rect_tilted', 'qa_area_horizon') {
        $base = @($Project, '--scene', (Join-Path $sceneDir "$name.luth"))
        $fp = "$Out\$name.pt.pfm"; $fe = "$Out\$name.est.pfm"; $fl = "$Out\$name.loop.pfm"
        $cp = Invoke-Shot ($base + $apt + @('--hdr', $fp)) "$Out\$name.pt.log"
        $ce = Invoke-Shot ($base + $aest + @('--sequence', "$Out\$name.seq.json", '--hdr', $fe)) "$Out\$name.est.log"
        $cl = Invoke-Shot ($base + $aloop + @('--hdr', $fl)) "$Out\$name.loop.log"
        $fn = "$Out\$name.nosp.pfm"
        $cn = Invoke-Shot ($base + $aest + @('--set', 'restirDi.spatialNeighbours=0', '--sequence', "$Out\$name.nosp.seq.json",
                                             '--hdr', $fn)) "$Out\$name.nosp.log"
        foreach ($k in $afx.rois.$name.PSObject.Properties.Name) {
            $roi = ($afx.rois.$name.$k) -join ','
            # A run that died (device loss) wrote no image: its rows go VOID instead of ending the whole script.
            $lum = { param($f) if (Test-Path $f) { ((& python $hdrStats $f $roi) | ConvertFrom-Json).rois[0].meanLum } }
            $p = & $lum $fp; $e = & $lum $fe; $l = & $lum $fl; $n = & $lum $fn
            $x = $afx.expected.$name.$k
            if ($null -in @($p, $e, $l, $n) -or ($x -gt 0 -and $p -le 0)) {
                Add-Row 'area' "$name.$k" 'all modes' $null 'images present' ("VOID(exit pt {0} est {1} loop {2} nosp {3})" -f $cp, $ce, $cl, $cn)
                continue
            }
            if ($x -le 0) {
                # Behind the one-sided emitter: every mode must read black.
                $mx = [math]::Max([math]::Max([math]::Max($p, $e), $l), $n)
                Add-Row 'area' "$name.$k" 'max radiance, behind the emitter' ([math]::Round($mx, 6)) '<=1e-4' (Status-For ([math]::Max([math]::Max($cp, $ce), $cl)) ($mx -le 1e-4))
                continue
            }
            Add-Row 'area' "$name.$k" 'PT / closed form' ([math]::Round($p / $x, 4)) '1+/-0.025' (Status-For $cp ([math]::Abs($p / $x - 1) -le 0.025))
            Add-Row 'area' "$name.$k" 'LTC loop / PT' ([math]::Round($l / $p, 4)) '1+/-0.02' (Status-For ([math]::Max($cp, $cl)) ([math]::Abs($l / $p - 1) -le 0.02))
            Add-Row 'area' "$name.$k" 'ReSTIR DI, no spatial reuse / PT' ([math]::Round($n / $p, 4)) '1+/-0.02' (Status-For ([math]::Max($cp, $cn)) ([math]::Abs($n / $p - 1) -le 0.02))
            Add-Row 'area' "$name.$k" 'ReSTIR DI, default reuse / PT' ([math]::Round($e / $p, 4)) '1+/-0.05' (Status-For ([math]::Max($cp, $ce)) ([math]::Abs($e / $p - 1) -le 0.05))
        }
    }
    # Glossy metal under the rect: the LTC specular and ReSTIR against the path tracer, whole image.
    $gb = @($Project, '--scene', (Join-Path $sceneDir 'qa_area_glossy.luth'))
    $gpt = "$Out\qa_area_glossy.pt.pfm"
    $c1 = Invoke-Shot ($gb + @('--width', '320', '--height', '240', '--set', 'harness.sky=0', '--set', 'pathTrace.maxBounces=1',
                               '--set', 'pathTrace.fireflyClamp=0', '--reference', '--frames', '4', '--spp', '256', '--hdr', $gpt)) "$Out\qa_area_glossy.pt.log"
    $c2 = Invoke-Shot ($gb + $aloop + @('--hdr', "$Out\qa_area_glossy.loop.pfm", '--compare', $gpt, '--metrics', "$Out\qa_area_glossy.loop.json")) "$Out\qa_area_glossy.loop.log"
    $c3 = Invoke-Shot ($gb + $aest + @('--sequence', "$Out\qa_area_glossy.seq.json", '--hdr', "$Out\qa_area_glossy.est.pfm",
                                       '--compare', $gpt, '--metrics', "$Out\qa_area_glossy.est.json")) "$Out\qa_area_glossy.est.log"
    foreach ($m in @(@('loop', 'LTC loop / PT', 0.05, $c2), @('est', 'ReSTIR DI (time-avg) / PT', 0.03, $c3))) {
        $j = Read-Json "$Out\qa_area_glossy.$($m[0]).json"
        if ($j) { Add-Row 'area' 'qa_area_glossy' $m[1] ([math]::Round($j.meanLumRatio, 4)) ("1+/-{0}" -f $m[2]) (Status-For ([math]::Max($c1, $m[3])) ([math]::Abs($j.meanLumRatio - 1) -le $m[2])) ("relMSE {0:N5}" -f $j.relMSE) }
        else    { Add-Row 'area' 'qa_area_glossy' $m[1] $null ("1+/-{0}" -f $m[2]) 'VOID(no metrics)' }
    }

    # Textured emitters (make_emitter_fixtures.py): a panel whose emissive map is half black. Light sampling must agree
    # with what a ray hit reads: the path tracer with and without light sampling, each against the closed form. ReSTIR DI
    # carries one mean per triangle, exact on the grid (also 200 m from the world origin); on the two-triangle quad it is an approximation and recorded only.
    $efx = Get-Content (Join-Path $PSScriptRoot 'fixtures\qa_emitter_rois.json') -Raw | ConvertFrom-Json
    $ept = @('--width', '320', '--height', '240', '--set', 'harness.sky=0', '--set', 'pathTrace.maxBounces=2',
             '--set', 'pathTrace.fireflyClamp=0', '--reference', '--frames', '4', '--spp', '4096')
    foreach ($name in 'qa_emitter_quad', 'qa_emitter_grid', 'qa_emitter_far') {
        $base = @($Project, '--scene', (Join-Path $sceneDir "$name.luth"))
        $fn = "$Out\$name.nee.pfm"; $fb = "$Out\$name.bsdf.pfm"; $fe = "$Out\$name.est.pfm"
        $cn = Invoke-Shot ($base + $ept + @('--hdr', $fn)) "$Out\$name.nee.log"
        $cb = Invoke-Shot ($base + $ept + @('--set', 'pathTrace.nee=0', '--hdr', $fb)) "$Out\$name.bsdf.log"
        $ce = Invoke-Shot ($base + $aest + @('--set', 'restirDi.spatialNeighbours=0', '--sequence', "$Out\$name.seq.json", '--hdr', $fe)) "$Out\$name.est.log"
        foreach ($k in $efx.rois.$name.PSObject.Properties.Name) {
            $roi = ($efx.rois.$name.$k) -join ','
            $n = (Roi-Lum $fn @($roi))[0].meanLum; $b = (Roi-Lum $fb @($roi))[0].meanLum; $e = (Roi-Lum $fe @($roi))[0].meanLum
            $x = [double]$efx.expected.$name.$k   # a lost run's NaN does not divide by a decimal
            Add-Row 'area' "$name.$k" 'PT, light sampling / BSDF only' ([math]::Round($n / $b, 4)) '1+/-0.02' (Status-For ([math]::Max($cn, $cb)) ([math]::Abs($n / $b - 1) -le 0.02))
            Add-Row 'area' "$name.$k" 'PT / closed form' ([math]::Round($n / $x, 4)) '1+/-0.025' (Status-For $cn ([math]::Abs($n / $x - 1) -le 0.025))
            $st = Status-For ([math]::Max($cb, $ce)) ([math]::Abs($e / $b - 1) -le 0.02)
            if ($name -eq 'qa_emitter_quad' -and $st -notlike 'VOID*') { $st = 'INFO' }
            Add-Row 'area' "$name.$k" 'ReSTIR DI, no spatial reuse / PT BSDF only' ([math]::Round($e / $b, 4)) '1+/-0.02' $st
        }
    }
}

# ---- Shadow ray origins ----
if ($Suites -contains 'shadows') {
    # Where a raster shadow ray starts and ends (make_shadow_fixtures.py). DI runs raw: full resolution, no denoiser, no
    # boiling filter. "loop" is the forward light loop that takes over when ReSTIR DI is off.
    $sroi = Get-Content (Join-Path $PSScriptRoot 'fixtures\qa_shadow_rois.json') -Raw | ConvertFrom-Json
    $sbase = @('--width', '480', '--height', '360', '--set', 'renderMode=0', '--set', 'harness.sky=0',
               '--set', 'restirGi.enabled=0', '--set', 'reflections.enabled=0', '--set', 'postProcess.taaEnabled=0')
    $sdi   = @('--set', 'restirDi.halfResolution=0', '--set', 'svgfDi.enabled=0', '--set', 'svgfDiSpec.enabled=0',
               '--set', 'restirDi.boilingStrength=0')

    # A 3 cm shadow behind a 3 cm curb, per light path.
    $scene = Join-Path $sceneDir 'qa_shadow_contact.luth'
    foreach ($v in @(@{ Tag = 'sun';        Set = @('--set', 'harness.local=0') },
                     @{ Tag = 'ReSTIR DI';  Set = @('--set', 'harness.sun=0') + $sdi },
                     @{ Tag = 'light loop'; Set = @('--set', 'harness.sun=0', '--set', 'restirDi.enabled=0') })) {
        $f = "$Out\qa_shadow_contact.$($v.Tag -replace ' ', '_').pfm"
        Remove-Item $f -ErrorAction SilentlyContinue
        $c = Invoke-Shot (@($Project, '--scene', $scene) + $sbase + $v.Set + @('--frames', '32', '--hdr', $f)) "$f.log"
        $l = Roi-Lum $f @(($sroi.contact.shadow -join ','), ($sroi.contact.open -join ','))
        $q = if ($l[1].meanLum -gt 0) { $l[0].meanLum / $l[1].meanLum } else { [double]::NaN }
        Add-Row 'shadows' "contact shadow of a 3 cm curb: $($v.Tag)" 'shadow / open floor' ([math]::Round($q, 4)) '<=0.02' (Status-For $c ($q -le 0.02))
    }

    # Area samples that face the receiver, at 45, 68 and 76 degrees from its normal.
    $scene = Join-Path $sceneDir 'qa_shadow_ceiling.luth'
    $keys = 'deg45', 'deg68', 'deg76'
    $list = @($keys | ForEach-Object { $sroi.ceiling.$_ -join ',' })
    $fp = "$Out\qa_shadow_ceiling.pt.pfm"; $fd = "$Out\qa_shadow_ceiling.di.pfm"
    Remove-Item $fp, $fd -ErrorAction SilentlyContinue
    $c1 = Invoke-Shot @($Project, '--scene', $scene, '--width', '480', '--height', '360', '--set', 'harness.sky=0',
                        '--set', 'pathTrace.maxBounces=1', '--set', 'pathTrace.fireflyClamp=0', '--reference', '--frames', '4',
                        '--spp', "$Spp", '--hdr', $fp) "$fp.log"
    $c2 = Invoke-Shot (@($Project, '--scene', $scene) + $sbase + $sdi + @('--set', 'restirDi.diSpecClamp=0', '--frames', '16',
                         '--seq-frames', '64', '--sequence', "$Out\qa_shadow_ceiling.seq.json", '--hdr', $fd)) "$fd.log"
    $p = Roi-Lum $fp $list; $d = Roi-Lum $fd $list
    for ($k = 0; $k -lt $keys.Count; $k++) {
        $q = if ($p[$k].meanLum -gt 0) { $d[$k].meanLum / $p[$k].meanLum } else { [double]::NaN }
        Add-Row 'shadows' "ceiling emitter, $($keys[$k])" 'ReSTIR DI / PT' ([math]::Round($q, 4)) '1+/-0.05' (Status-For ([math]::Max($c1, $c2)) ([math]::Abs($q - 1) -le 0.05))
    }

    # Nothing occludes, so no pixel may be dark: at the world origin, 250 m out, and with both ray offsets at zero (the
    # control, which must hit its own surface).
    $scene = Join-Path $sceneDir 'qa_shadow_acne.luth'
    foreach ($v in @(@{ Tag = 'origin'; Offset = @('0', '0', '0'); Control = $false }, @{ Tag = 'far'; Offset = @('200', '0', '150'); Control = $false },
                     @{ Tag = 'control'; Offset = @('200', '0', '150'); Control = $true })) {
        $o = $v.Offset
        $moved = "$Out\qa_shadow_acne.$($v.Tag).luth"
        & python (Join-Path $PSScriptRoot 'translate_scene.py') $scene $moved @o
        if ($v.Control) {
            $j = Get-Content $moved -Raw | ConvertFrom-Json
            foreach ($e in $j.entities) {
                if (-not $e.directionalLight) { continue }
                $e.directionalLight | Add-Member -Force rtNormalEpsilon 0.0
                $e.directionalLight | Add-Member -Force rtOriginEpsilon 0.0
            }
            [System.IO.File]::WriteAllText($moved, ($j | ConvertTo-Json -Depth 12))
        }
        $f = "$Out\qa_shadow_acne.$($v.Tag).pfm"
        Remove-Item $f -ErrorAction SilentlyContinue
        $c = Invoke-Shot (@($Project, '--scene', $moved) + $sbase + @('--frames', '16', '--hdr', $f)) "$f.log"
        $worst = 1.0
        foreach ($r in Roi-Lum $f @(($sroi.acne.floor -join ','), ($sroi.acne.far_floor -join ','), ($sroi.acne.wall -join ','))) {
            $q = if ($r.meanLum -gt 0) { $r.minLum / $r.meanLum } else { 0.0 }
            if ($q -lt $worst) { $worst = $q }
        }
        if ($v.Control) { Add-Row 'shadows' 'self-shadowing, no ray offset (control)' 'darkest pixel / mean' ([math]::Round($worst, 4)) '<0.8' (Status-For $c ($worst -lt 0.8)) }
        else { Add-Row 'shadows' "self-shadowing, moved by ($($o -join ', ')) m" 'darkest pixel / mean' ([math]::Round($worst, 4)) '>=0.8' (Status-For $c ($worst -ge 0.8)) }
    }
}

if ($Suites -contains 'fog') {
    $fDir = Join-Path $Out 'fog'
    New-Item -ItemType Directory -Force $fDir | Out-Null
    & python (Join-Path $PSScriptRoot 'make_fog_fixtures.py') --expected $fDir | Out-Null
    $fogRois = Read-Json (Join-Path $PSScriptRoot 'fixtures\qa_fog_rois.json')
    $fogBase = @($Project, '--width', '320', '--height', '240', '--fog', 'on')
    function Fog-Shot([string] $name, [string] $tag, [string[]] $extra, [bool] $pt) {
        $argv = $fogBase + @('--scene', (Join-Path $sceneDir "$name.luth"), '--hdr', "$fDir\$tag.pfm") + $extra
        if ($pt) { $argv += @('--reference', '--frames', '4', '--spp', "$Spp") }
        else     { $argv += @('--set', 'renderMode=0', '--frames', '64') }
        return Invoke-Shot $argv "$fDir\$tag.log"
    }

    # 1. Closed form: an absorbing medium in front of an emissive wall (L = exp(-tau)), then sun-only single scatter.
    foreach ($c in @(@{ N = 'qa_fog_absorb'; X = @() }, @{ N = 'qa_fog_absorb_exp'; X = @() },
                     @{ N = 'qa_fog_sun'; X = @('--set', 'harness.sky=0') })) {
        foreach ($mode in 'raster', 'pt') {
            $extra = $c.X; if ($mode -eq 'pt') { $extra += @('--set', 'pathTrace.maxBounces=1') }
            $code = Fog-Shot $c.N "$($c.N).$mode" $extra ($mode -eq 'pt')
            $m = Hdr-Compare "$fDir\$($c.N).$mode.pfm" "$fDir\$($c.N).pfm"
            $tol = if ($mode -eq 'pt') { 0.02 } else { 0.05 }
            Add-Row 'fog' "$($c.N).$mode" 'vs closed form, lumRatio' ([math]::Round($m.lumRatio, 4)) "1+/-$tol" (Status-For $code ([math]::Abs($m.lumRatio - 1) -le $tol)) ("relMSE {0:E1}" -f $m.relMSE)
        }
    }
    # Control: the opposite phase sign must miss the forward-scattering closed form by far more than the tolerance.
    $code = Fog-Shot 'qa_fog_sun' 'qa_fog_sun.negg' @('--set', 'harness.sky=0', '--set', 'scene:environment.fog.anisotropy=-0.6') $false
    $m = Hdr-Compare "$fDir\qa_fog_sun.negg.pfm" "$fDir\qa_fog_sun.pfm"
    Add-Row 'fog' 'qa_fog_sun: control, phase sign flipped' 'vs closed form, lumRatio' ([math]::Round($m.lumRatio, 4)) 'off by >20% (fails)' (Status-For $code ([math]::Abs($m.lumRatio - 1) -gt 0.2))

    # 2. Furnace: albedo 1 in a uniform sky reads 1. The raster's open slab is exact by construction of its sky term;
    #    the path tracer's slab is closed below by an emissive black floor so every path ends on radiance 1.
    $code = Fog-Shot 'qa_fog_furnace' 'qa_fog_furnace.raster' @('--env', $uniformEnv, '--expect', '1', '--metrics', "$fDir\qa_fog_furnace.raster.json") $false
    $a = (Read-Json "$fDir\qa_fog_furnace.raster.json").absolute
    Add-Row 'fog' 'furnace.raster' 'meanRelErr vs 1.0' ([math]::Round($a.meanRelErr, 4)) '+/-0.05' (Status-For $code ($a -and [math]::Abs($a.meanRelErr) -le 0.05))
    $code = Fog-Shot 'qa_fog_furnace_floor' 'qa_fog_furnace_floor.pt' @('--env', $uniformEnv, '--expect', '1', '--set', 'pathTrace.maxBounces=64', '--metrics', "$fDir\qa_fog_furnace_floor.pt.json") $true
    $a = (Read-Json "$fDir\qa_fog_furnace_floor.pt.json").absolute
    Add-Row 'fog' 'furnace.pt (multiple scattering)' 'meanRelErr vs 1.0' ([math]::Round($a.meanRelErr, 4)) '+/-0.02' (Status-For $code ($a -and [math]::Abs($a.meanRelErr) -le 0.02))

    # 3. Cutout shafts against the single-scatter path tracer; the solid roof is the control (shafts must vanish).
    $lit = @{}; $cs = 0
    foreach ($v in 'qa_fog_shaft', 'qa_fog_shaft_solid') {
        $c1 = Fog-Shot $v "$v.pt" @('--set', 'pathTrace.maxBounces=1') $true
        $c2 = Fog-Shot $v "$v.raster" @() $false
        $cs = [math]::Max($cs, $c2)
        $m = Hdr-Compare "$fDir\$v.raster.pfm" "$fDir\$v.pt.pfm"
        $r = Roi-Lum "$fDir\$v.raster.pfm" @(($fogRois.shaft.lit -join ','), ($fogRois.shaft.dark -join ','))
        $p = Roi-Lum "$fDir\$v.pt.pfm" @(($fogRois.shaft.lit -join ','), ($fogRois.shaft.dark -join ','))
        $lit[$v] = $r[0].meanLum
        if ($v -eq 'qa_fog_shaft') {
            $code = [math]::Max($c1, $c2)
            Add-Row 'fog' 'shafts: raster/PT' 'lumRatio' ([math]::Round($m.lumRatio, 4)) '1+/-0.10' (Status-For $code ([math]::Abs($m.lumRatio - 1) -le 0.10)) ("relMSE {0:N4}" -f $m.relMSE)
            $ratio = if ($p[0].meanLum -gt 0) { $r[0].meanLum / $p[0].meanLum } else { $null }
            Add-Row 'fog' 'shafts: lit shaft raster/PT' 'ROI ratio' ([math]::Round($ratio, 4)) '1+/-0.10' (Status-For $code ($ratio -ne $null -and [math]::Abs($ratio - 1) -le 0.10)) ("PT {0:N5}" -f $p[0].meanLum)
            $leak = if ($r[0].meanLum -gt 0) { $r[1].meanLum / $r[0].meanLum } else { $null }
            Add-Row 'fog' 'shafts: between shafts / in shaft' 'raster ROI ratio' ([math]::Round($leak, 4)) '<=0.05' (Status-For $code ($leak -ne $null -and $leak -le 0.05)) ("PT {0:N5}" -f $p[1].meanLum)
        }
    }
    $ctl = if ($lit['qa_fog_shaft'] -gt 0) { $lit['qa_fog_shaft_solid'] / $lit['qa_fog_shaft'] } else { $null }
    Add-Row 'fog' 'shafts: control, solid roof' 'shaft ROI / cutout shaft ROI' ([math]::Round($ctl, 4)) '<=0.10' (Status-For $cs ($ctl -ne $null -and $ctl -le 0.10))

    # 4. A sealed room stays black: its fog (fog on minus off) against the same room without a roof.
    $fogOnly = @{}
    foreach ($v in 'qa_fog_sealed', 'qa_fog_open') {
        $c1 = Fog-Shot $v "$v.on" @() $false
        $c2 = Invoke-Shot ($fogBase[0..4] + @('--fog', 'off', '--set', 'renderMode=0', '--scene', (Join-Path $sceneDir "$v.luth"), '--hdr', "$fDir\$v.off.pfm", '--frames', '64')) "$fDir\$v.off.log"
        $on = Roi-Lum "$fDir\$v.on.pfm" @('0.5,0.5,2'); $off = Roi-Lum "$fDir\$v.off.pfm" @('0.5,0.5,2')
        $fogOnly[$v] = @{ code = [math]::Max($c1, $c2); lum = $on[0].meanLum - $off[0].meanLum }
    }
    $sr = if ($fogOnly['qa_fog_open'].lum -gt 0) { $fogOnly['qa_fog_sealed'].lum / $fogOnly['qa_fog_open'].lum } else { $null }
    Add-Row 'fog' 'sealed room (fog only) / open room' 'mean lum ratio' ([math]::Round($sr, 5)) '<=0.002' (Status-For ([math]::Max($fogOnly['qa_fog_sealed'].code, $fogOnly['qa_fog_open'].code)) ($sr -ne $null -and $sr -le 0.002)) ("open {0:N4}" -f $fogOnly['qa_fog_open'].lum)
}

$scenes = @(
    @{ Name = 'Sponza';     Kind = 'semi-open'; Scene = 'Sponza.luth' },
    @{ Name = 'Dimitrescu'; Kind = 'enclosed';  Scene = 'Dimitrescu_MainHall.luth' },
    @{ Name = 'Bistro';     Kind = 'outdoor';   Scene = 'Bistro.luth' }
)
$testScenes = Join-Path (Split-Path -Parent $TestProject) 'assets\scenes'
# Scene captures are scored in exposed units (what the display transform receives): relMSE's denominator floor
# (ImageMetrics k_RelEps) is absolute, so it only means "near black" at display scale, not in nits. The realtime
# runs force renderMode=0: a project may persist the path tracer as its render mode.
$sceneCommon = @('--hdr-exposed')
$rasterOnly  = @('--set', 'renderMode=0')

# ---- Geometry: GPU-driven culling, LODs shared by raster and the TLAS, VRAM budget ----
# Every gate has a negative control that must fail: a biased HZB test must false-cull, a TLAS pinned to LOD 0 under a
# coarse raster LOD must self-shadow, a forced LOD 2 must exceed the auto-LOD error bound, a 256 MB texture budget
# must cap textures. Results: docs/development/quality/geometry-scale.md.
if ($Suites -contains 'geometry') {
    $gDir = Join-Path $Out 'geometry'
    New-Item -ItemType Directory -Force $gDir | Out-Null
    $idsCompare = Join-Path $PSScriptRoot 'ids_compare.py'
    # A gate whose run wrote nothing must show up as a lost measurement, never as a missing row.
    function Missing-Row([string] $case) { Add-Row 'geometry' $case 'result' 'missing' 'present' 'VOID(no result)' 'run produced no result file' }
    # Short --bench-stats run: what the cull kept (items, main draws, main triangles) for one configuration.
    function Bench-Geo([string] $scene, [string[]] $sets, [string] $tag, [string] $camera = '') {
        $j = "$gDir\stats.$tag.json"
        $argv = @($TestProject, '--scene', $scene, '--width', "$SceneWidth", '--height', "$SceneHeight", '--wind', 'off',
                  '--bench', $j, '--bench-frames', '8', '--bench-stats') + $rasterOnly
        if ($camera) { $argv += @('--camera', $camera) }
        foreach ($kv in $sets) { $argv += @('--set', $kv) }
        $c = Invoke-Shot $argv "$gDir\stats.$tag.log"
        $b = Read-Json $j
        if (-not $b) { return $null }
        return [pscustomobject]@{ code = $c; items = $b.geometry.cullItems.mean; draws = $b.geometry.cullMainDraws.mean;
                                  tris = $b.geometry.cullMainTriangles.mean }
    }

    # Raster == RT under LOD: a sun-lit sphere forced to its coarsest LOD. Raster draws the facets; if the TLAS kept the
    # smooth LOD 0 sphere (which lies outside the facets) every sun ray from the lit side would hit it.
    $lodScene = Join-Path $sceneDir 'qa_lod_sphere.luth'
    $lum = @{}
    foreach ($v in @(@{ Tag = 'lod0'; Set = @('geometry.forceLod=0') },
                     @{ Tag = 'coarse'; Set = @('geometry.forceLod=8') },
                     @{ Tag = 'coarse-tlas-lod0'; Set = @('geometry.forceLod=8', 'geometry.tlasLodOverride=0') })) {
        $sets = @(); foreach ($kv in $v.Set) { $sets += @('--set', $kv) }
        $f = "$gDir\lodsphere.$($v.Tag).pfm"
        $c = Invoke-Shot (@($Project, '--scene', $lodScene, '--width', '320', '--height', '240', '--frames', '24',
                            '--hdr', $f) + $sets) "$gDir\lodsphere.$($v.Tag).log"
        $lum[$v.Tag] = @{ code = $c; lum = (Roi-Lum $f @('0.5,0.5,0.40'))[0].meanLum }
    }
    $r1 = $lum['coarse'].lum / $lum['lod0'].lum; $r2 = $lum['coarse-tlas-lod0'].lum / $lum['lod0'].lum
    Add-Row 'geometry' 'raster==RT: coarsest LOD sphere, TLAS follows raster' 'lit lum / LOD 0' ([math]::Round($r1, 4)) '1+/-0.10' (Status-For ([math]::Max($lum['coarse'].code, $lum['lod0'].code)) ([math]::Abs($r1 - 1) -le 0.10))
    Add-Row 'geometry' 'raster==RT: negative control, TLAS pinned to LOD 0' 'lit lum / LOD 0' ([math]::Round($r2, 4)) '<=0.5 (caught)' (Status-For $lum['coarse-tlas-lod0'].code ($r2 -le 0.5))

    # Culling far from the world origin: quads 0.5 and 1 mm off a wall, 250 m out, 1 cm near plane, the camera facing the wall.
    # Projecting the boxes with an absolute float32 matrix drops them behind their own wall. A pose lasts four frames: a quad
    # goes missing only once its test has failed in two frames running, with the wall drawn early in both.
    $inv = [cultureinfo]::InvariantCulture
    & python (Join-Path $PSScriptRoot 'make_cull_fixture.py') (Join-Path $sceneDir 'qa_box_a80.luth') "$gDir\cull_far.luth" 200 0 150
    function Far-Pose([int] $i) {
        $x = 0.4 * [math]::Sin(0.7 * $i); $y = 0.2 * [math]::Cos(1.1 * $i); $z = 0.7 * [math]::Sin(0.37 * $i)
        $c = [math]::Cos(57 * [math]::PI / 180); $s = [math]::Sin(57 * [math]::PI / 180)   # YAW of make_cull_fixture.py
        $ex = 200 + $c * $x + $s * $z; $ez = 150 + $c * $z - $s * $x
        return (@($ex, $y, $ez, ($ex - 10 * $s), $y, ($ez - 10 * $c), 70) | ForEach-Object { ([double]$_).ToString('0.####', $inv) }) -join ','
    }
    $ev = @(); for ($f = 4; $f -lt 96; $f += 4) { $ev += @('--seq-event', "${f}:move:$(Far-Pose ($f / 4))") }
    $far = @{}
    foreach ($v in @(@{ Tag = 'frustum'; Set = 'geometry.occlusion=false' }, @{ Tag = 'occlusion'; Set = 'geometry.occlusion=true' },
                     @{ Tag = 'bias'; Set = 'geometry.hzbDebugBias=true' })) {
        $dir = "$gDir\cull.far.$($v.Tag)"
        Remove-Item -Recurse -Force $dir -ErrorAction SilentlyContinue
        $far[$v.Tag] = Invoke-Shot (@($Project, '--scene', "$gDir\cull_far.luth", '--width', '960', '--height', '540', '--frames', '48', '--camera', (Far-Pose 0),
                                      '--near', '0.01', '--set', 'renderMode=0', '--set', $v.Set, '--sequence', "$dir.seq.json", '--seq-frames', '96',
                                      '--seq-dump-ids', $dir) + $ev) "$dir.log"
    }
    foreach ($v in 'occlusion', 'bias') {
        $r = $null
        if ((Test-Path "$gDir\cull.far.frustum") -and (Test-Path "$gDir\cull.far.$v")) { $r = (& python $idsCompare "$gDir\cull.far.frustum" "$gDir\cull.far.$v") | ConvertFrom-Json }
        $case = if ($v -eq 'bias') { 'culling: decals 250 m out, negative control (HZB biased)' } else { 'culling: decals on a wall 250 m out' }
        if (-not $r) { Missing-Row $case; continue }
        Add-Row 'geometry' $case 'false-occlusion px (instance dropped)' $r.droppedPixels $(if ($v -eq 'bias') { '>0 (caught)' } else { '0' }) (Status-For ([math]::Max($far.frustum, $far[$v])) ($(if ($v -eq 'bias') { $r.droppedPixels -gt 0 } else { $r.droppedPixels -eq 0 }))) ("{0} frames" -f $r.frames)
    }

    if (Test-Path $TestProject) {
        # Warm-up: a first open after an artifact bump re-imports models and materials, and textures can land after
        # the capture; one throwaway run per scene keeps that out of every measurement below.
        foreach ($s in $scenes) {
            [void](Invoke-Shot @($TestProject, '--scene', (Join-Path $testScenes $s.Scene), '--width', '320', '--height', '180',
                                 '--frames', '8', '--shot', "$gDir\warm.$($s.Name).png") "$gDir\warm.$($s.Name).log")
        }

        # Culling correctness: a camera path through occluders and back (stale visibility on the return leg), the
        # per-pixel EntityID of every frame compared against the frustum-only run. No instance may go missing.
        $paths = @{
            Sponza = @{ Scene = 'Sponza.luth'; From = @(-9.0, 1.6, 0.0); To = @(9.0, 1.6, 0.0); Look = 10.0 }
            Bistro = @{ Scene = 'Bistro.luth'; From = @(-26.4, 3.2, 11.2); To = @(-2.0, 2.0, 1.0); Look = 12.0 }
        }
        # The same path 250 m from the world origin with a 1 cm near plane: the cull's nearest corner and the rasterized
        # depth must come from the same arithmetic. This path is the coverage check; the decal rows above are the sensitive one.
        $far = @(200.0, 0.0, 150.0)
        $paths['Sponza250m'] = @{ Scene = "$gDir\sponza_far.luth"; Near = 0.01; Look = 10.0
                                  From = @((-9.0 + $far[0]), 1.6, $far[2]); To = @((9.0 + $far[0]), 1.6, $far[2]) }
        & python (Join-Path $PSScriptRoot 'translate_scene.py') (Join-Path $testScenes 'Sponza.luth') $paths['Sponza250m'].Scene @far
        foreach ($name in 'Sponza', 'Bistro', 'Sponza250m') {
            $p = $paths[$name]
            $scenePath = if ($p.Near) { $p.Scene } else { Join-Path $testScenes $p.Scene }
            $nearArg = @('--near', $(if ($p.Near) { "$($p.Near)" } else { '0.05' }))
            $frames = 48
            $ev = @()
            for ($f = 1; $f -lt $frames; $f += 2) {
                $t = $f / ($frames - 1)
                # Out along the path for 2/3, then back with the view swung round: the early pass then draws last
                # frame's set from a different place, the case where a non-conservative test would drop geometry.
                $u = if ($t -lt 0.66) { $t / 0.66 } else { 1.0 - ($t - 0.66) / 0.34 }
                $x = $p.From[0] + ($p.To[0] - $p.From[0]) * $u
                $y = $p.From[1] + ($p.To[1] - $p.From[1]) * $u
                $z = $p.From[2] + ($p.To[2] - $p.From[2]) * $u
                $a = 2.0 * [math]::PI * $t
                $tx = $x + $p.Look * [math]::Cos($a); $tz = $z + $p.Look * [math]::Sin($a)
                $ev += @('--seq-event', ("{0}:move:{1:F3},{2:F3},{3:F3},{4:F3},{5:F3},{6:F3},70" -f $f, $x, $y, $z, $tx, $y, $tz))
            }
            $cam = "{0},{1},{2},{3},{4},{5},70" -f $p.From[0], $p.From[1], $p.From[2], ($p.From[0] + $p.Look), $p.From[1], $p.From[2]
            $codes = @{}
            foreach ($v in @(@{ Tag = 'frustum'; Set = 'geometry.occlusion=false' }, @{ Tag = 'occlusion'; Set = 'geometry.occlusion=true' },
                             @{ Tag = 'bias'; Set = 'geometry.hzbDebugBias=true' }, @{ Tag = 'legacy'; Set = 'geometry.gpuDriven=false' })) {
                $dir = "$gDir\cull.$name.$($v.Tag)"
                Remove-Item -Recurse -Force $dir -ErrorAction SilentlyContinue
                # 48 warm-up frames: in the first frames after load, a draw-list upload gate or an LOD whose BLAS is
                # still building can move a seam pixel between two runs of the same configuration (seen in the
                # per-object path too); the gate measures culling, not load settling.
                $codes[$v.Tag] = Invoke-Shot (@($TestProject, '--scene', $scenePath, '--width', '960',
                                                '--height', '540', '--frames', '48', '--camera', $cam, '--wind', 'off',
                                                '--set', $v.Set, '--sequence', "$dir.seq.json", '--seq-frames', "$frames",
                                                '--seq-dump-ids', $dir) + $nearArg + $ev + $rasterOnly) "$dir.log"
            }
            $on   = (& python $idsCompare "$gDir\cull.$name.frustum" "$gDir\cull.$name.occlusion") | ConvertFrom-Json
            $bias = (& python $idsCompare "$gDir\cull.$name.frustum" "$gDir\cull.$name.bias") | ConvertFrom-Json
            $leg  = (& python $idsCompare "$gDir\cull.$name.legacy" "$gDir\cull.$name.frustum") | ConvertFrom-Json
            if (-not $on -or -not $bias -or -not $leg -or $on.frames -lt $frames - 1) { Missing-Row "culling: $name"; continue }
            $c = [math]::Max($codes['frustum'], $codes['occlusion'])
            # Culling keeps or drops a whole draw item and the EntityID is per item, so a pixel whose frustum-run
            # instance is absent from the occlusion frame is a false occlusion: exactly zero. Exact-depth ties (the
            # two-pass split reorders the prepass) are no missing geometry: a pixel traded between two instances both
            # still drawn, or an instance a pixel or so large that lost its every pixel at unchanged depth. Trades must
            # stay single pixels on a shared edge, and ties of both kinds rare: the cap also bounds what a coincident
            # duplicate, the one thing depth cannot see going missing, could hide.
            Add-Row 'geometry' "culling: $name occlusion vs frustum-only" 'false-occlusion px (instance dropped)' $on.droppedPixels '0' (Status-For $c ($on.droppedPixels -eq 0)) ("{0} frames, {1} px" -f $on.frames, $on.pixels)
            $tradeMax = [math]::Floor($on.pixels * 1e-6)
            $ties = $on.tradedPixels + $on.tiedPixels
            Add-Row 'geometry' "culling: $name depth ties vs frustum-only" 'px that changed owner at a tie' $ties "<=$tradeMax, trades at one depth" (Status-For $c ($ties -le $tradeMax -and $on.tradedFar -eq 0)) ("{0} traded ({1} at another depth), {2} lost by instances gone from the frame" -f $on.tradedPixels, $on.tradedFar, $on.tiedPixels)
            Add-Row 'geometry' "culling: $name negative control (HZB biased 25 % nearer)" 'false-occlusion px (instance dropped)' $bias.droppedPixels '>0 (caught)' (Status-For $codes['bias'] ($bias.droppedPixels -gt 0)) ("worst frame {0}" -f $bias.worstFramePixels)
            # The GPU path against the per-object path (different code: frustum test, compaction, bucket draws), so a
            # bug both culled runs share cannot cancel. Bucket order can flip exact-depth ties, a few pixels at most;
            # a dropped or misplaced draw costs a whole mesh.
            $legFrac = $leg.differingPixels / $leg.pixels
            Add-Row 'geometry' "culling: $name GPU-driven (frustum) vs per-object path" 'differing EntityID px' $leg.differingPixels '<=5e-5 of px, <=64 in any frame' (Status-For ([math]::Max($codes['legacy'], $codes['frustum'])) ($legFrac -le 5e-5 -and $leg.worstFramePixels -le 64)) ("worst frame {0} px" -f $leg.worstFramePixels)
            # And occlusion must actually cull: fewer main-list draws than frustum-only from the same viewpoint.
            $so = Bench-Geo $scenePath @('geometry.occlusion=true') "cull.$name.occ" $cam
            $sf = Bench-Geo $scenePath @('geometry.occlusion=false') "cull.$name.frust" $cam
            if ($so -and $sf) {
                Add-Row 'geometry' "culling: $name occlusion is active" 'main draws occl / frustum' ("{0:N0} / {1:N0}" -f $so.draws, $sf.draws) 'occl < frustum <= items' (Status-For ([math]::Max($so.code, $sf.code)) ($so.draws -lt $sf.draws -and $sf.draws -le $so.items)) ("{0:N0} items" -f $so.items)
            } else { Missing-Row "culling: $name occlusion is active" }
        }

        # LOD error: auto LOD against LOD 0 on the same frame, on the EntityID buffer (deterministic, no lighting
        # noise: any geometry change reshuffles ReSTIR/TAA noise, which a lit metric would count). A projected error of
        # at most 1 px may move a silhouette by one pixel, so pixels are matched within a 3x3 neighbourhood; forced
        # LOD 2 is the control that must exceed the bound. The lit-image relMSE is recorded alongside.
        foreach ($s in $scenes) {
            $scene = Join-Path $testScenes $s.Scene
            $codes = @{}
            foreach ($v in @(@{ Tag = 'lod0'; Set = 'geometry.forceLod=0' }, @{ Tag = 'auto'; Set = 'geometry.forceLod=-1' }, @{ Tag = 'lod2'; Set = 'geometry.forceLod=2' })) {
                $dir = "$gDir\lod.$($s.Name).$($v.Tag)"
                Remove-Item -Recurse -Force $dir -ErrorAction SilentlyContinue
                $extra = @('--hdr', "$dir.pfm")
                if ($v.Tag -ne 'lod0') { $extra += @('--compare', "$gDir\lod.$($s.Name).lod0.pfm", '--metrics', "$dir.json") }
                $codes[$v.Tag] = Invoke-Shot (@($TestProject, '--scene', $scene, '--width', "$SceneWidth", '--height', "$SceneHeight",
                                                '--frames', '32', '--wind', 'off', '--set', $v.Set, '--sequence', "$dir.seq.json",
                                                '--seq-frames', '2', '--seq-dump-ids', $dir) + $extra + $sceneCommon + $rasterOnly) "$dir.log"
            }
            $px = $SceneWidth * $SceneHeight * 2
            $au = (& python $idsCompare "$gDir\lod.$($s.Name).lod0" "$gDir\lod.$($s.Name).auto" --tolerance 1) | ConvertFrom-Json
            $l2 = (& python $idsCompare "$gDir\lod.$($s.Name).lod0" "$gDir\lod.$($s.Name).lod2" --tolerance 1) | ConvertFrom-Json
            $ma = Read-Json "$gDir\lod.$($s.Name).auto.json"
            if (-not $au -or -not $l2 -or $au.frames -lt 2 -or $l2.frames -lt 2) { Missing-Row "LOD error: $($s.Name)"; continue }
            $fa = $au.differingPixels / $px; $f2 = $l2.differingPixels / $px
            Add-Row 'geometry' "LOD error: $($s.Name) auto vs LOD 0" 'px beyond 1 px' ([math]::Round($fa, 6)) '<=0.0005' (Status-For ([math]::Max($codes['lod0'], $codes['auto'])) ($fa -le 0.0005)) ("lit relMSE {0:N5}" -f $ma.relMSE)
            Add-Row 'geometry' "LOD error: $($s.Name) negative control (forced LOD 2)" 'px beyond 1 px' ([math]::Round($f2, 6)) '>0.0005 (caught)' (Status-For $codes['lod2'] ($f2 -gt 0.0005))
            # The error gate passes trivially if nothing ever leaves LOD 0: auto must draw fewer triangles than LOD 0.
            $ta = Bench-Geo $scene @('geometry.forceLod=-1') "lod.$($s.Name).auto"
            $t0 = Bench-Geo $scene @('geometry.forceLod=0') "lod.$($s.Name).lod0"
            if ($ta -and $t0) {
                Add-Row 'geometry' "LOD: $($s.Name) auto LOD coarsens" 'main triangles auto / LOD 0' ([math]::Round($ta.tris / [math]::Max($t0.tris, 1), 4)) '<1' (Status-For ([math]::Max($ta.code, $t0.code)) ($ta.tris -lt $t0.tris)) ("{0:N0} vs {1:N0}" -f $ta.tris, $t0.tris)
            } else { Missing-Row "LOD: $($s.Name) auto LOD coarsens" }
        }

        # Parity with the reference build at LOD 0. The renderer is bit-deterministic, but the cook reorders triangles
        # (BVH, per-primitive coverage hash), so some noise realizations change. The reference against itself one frame
        # later is recorded as a floor; it is dominated by sparse specular sparkles, so the gate is fixed instead:
        # relMSE <= 1e-3 and mean luminance within 1 %, and the same build at forced LOD 2 must break the bound.
        if ($RefExe -and (Test-Path $RefExe) -and (Test-Path $RefProject)) {
            $refScenes = Join-Path (Split-Path -Parent $RefProject) 'assets\scenes'
            foreach ($s in $scenes) {
                $common = @('--width', "$SceneWidth", '--height', "$SceneHeight", '--wind', 'off') + $sceneCommon + $rasterOnly
                $refScene = Join-Path $refScenes $s.Scene
                # Float references: the reference build may predate PFM --compare, so its own floor is scored here.
                $ref32 = "$gDir\parity.$($s.Name).ref32.pfm"; $ref33 = "$gDir\parity.$($s.Name).ref33.pfm"
                Lock-Gpu
                $null = Start-Process $RefExe -ArgumentList (@($RefProject, '--scene', $refScene, '--frames', '8', '--shot', "$gDir\parity.$($s.Name).refwarm.png") + $common) -WorkingDirectory $RefRoot -Wait -PassThru -WindowStyle Hidden
                $p1 = Start-Process $RefExe -ArgumentList (@($RefProject, '--scene', $refScene, '--frames', '32', '--hdr', $ref32) + $common) -WorkingDirectory $RefRoot -Wait -PassThru -WindowStyle Hidden
                $p2 = Start-Process $RefExe -ArgumentList (@($RefProject, '--scene', $refScene, '--frames', '33', '--hdr', $ref33) + $common) -WorkingDirectory $RefRoot -Wait -PassThru -WindowStyle Hidden
                $c3 = Invoke-Shot (@($TestProject, '--scene', (Join-Path $testScenes $s.Scene), '--frames', '32', '--set', 'geometry.forceLod=0',
                                     '--hdr', "$gDir\parity.$($s.Name).new.hdr", '--compare', $ref32, '--metrics', "$gDir\parity.$($s.Name).new.json") + $common) "$gDir\parity.$($s.Name).new.log"
                $c4 = Invoke-Shot (@($TestProject, '--scene', (Join-Path $testScenes $s.Scene), '--frames', '32', '--set', 'geometry.forceLod=2',
                                     '--hdr', "$gDir\parity.$($s.Name).lod2.hdr", '--compare', $ref32, '--metrics', "$gDir\parity.$($s.Name).lod2.json") + $common) "$gDir\parity.$($s.Name).lod2.log"
                $fl = if ((Test-Path $ref32) -and (Test-Path $ref33)) { Hdr-Compare $ref33 $ref32 } else { $null }
                $nw = Read-Json "$gDir\parity.$($s.Name).new.json"; $l2 = Read-Json "$gDir\parity.$($s.Name).lod2.json"
                if (-not ($fl -and $nw -and $l2)) { Missing-Row "parity: $($s.Name)"; continue }
                $code = [math]::Max([math]::Max($p1.ExitCode, $p2.ExitCode), $c3)
                Add-Row 'geometry' "parity: $($s.Name) LOD 0 vs reference build" 'relMSE' ([math]::Round($nw.relMSE, 5)) '<=1e-3, lum 1+/-0.01' (Status-For $code ($nw.relMSE -le 1e-3 -and [math]::Abs($nw.meanLumRatio - 1) -le 0.01)) ("lum ratio {0:N4}; floor (ref +1 frame) {1:N5}" -f $nw.meanLumRatio, $fl.relMSE)
                Add-Row 'geometry' "parity: $($s.Name) negative control (forced LOD 2)" 'relMSE' ([math]::Round($l2.relMSE, 5)) '>1e-3 (caught)' (Status-For $c4 ($l2.relMSE -gt 1e-3))
            }
        }

        # VRAM: the Bistro ledger under the default budget, and enforcement under a 256 MB texture budget.
        $bistro = Join-Path $testScenes 'Bistro.luth'
        foreach ($v in @(@{ Tag = 'default'; Set = @() }, @{ Tag = 'tex256'; Set = @('--set', 'memory.textureBudgetMB=256') })) {
            $j = "$gDir\vram.$($v.Tag).json"
            $c = Invoke-Shot (@($TestProject, '--scene', $bistro, '--width', '1920', '--height', '1080', '--wind', 'off',
                                '--bench', $j, '--bench-frames', '30', '--bench-stats') + $v.Set + $rasterOnly) "$gDir\vram.$($v.Tag).log"
            $b = Read-Json $j
            if (-not $b) { Missing-Row "VRAM: $($v.Tag)"; continue }
            if ($v.Tag -eq 'default') {
                Add-Row 'geometry' 'VRAM: Bistro device-local usage' 'MB' ([math]::Round($b.vram.deviceLocalUsageMB, 0)) ("<={0:N0}" -f $b.vram.budgetMB) (Status-For $c ($b.vram.deviceLocalUsageMB -le $b.vram.budgetMB)) ("textures {0:N0} MB, BLAS {1:N0} MB, geometry pool {2:N0} MB" -f $b.vram.textureMB, $b.vram.classAccelStructureMB, $b.vram.geometryPoolMB)
            } else {
                Add-Row 'geometry' 'VRAM: 256 MB texture budget enforced' 'texture MB' ([math]::Round($b.vram.textureMB, 2)) '<=256.3 and capped>0' (Status-For $c ($b.vram.textureMB -le 256.0 * 1.001 -and $b.vram.texturesCapped -gt 0)) ("{0} textures capped, {1} mips skipped" -f $b.vram.texturesCapped, $b.vram.textureMipsSkipped)
            }
        }
    }
}

# ---- Radiance cache: reflections of the room, leaks, cost ----
if ($Suites -contains 'cache') {
    # Mirror floor in the lit a = 0.5 box: the floor shows the room only through reflection hits, which read the cache;
    # without the cache the image must fall outside the gate (control). Leak hall: a hall 5 cm above sunlit ground,
    # open behind the camera; far down it a cache voxel spans both floors, so its far end (ROI) is where a leak shows.
    $cases = @(
        @{ Name = 'qa_box_a50_mirror'; Gate = 0.10; Roi = $null },
        @{ Name = 'qa_leak_hall';      Gate = 0.25; Roi = '0.5,0.55,0.06' }
    )
    foreach ($c in $cases) {
        $scene = Join-Path $sceneDir "$($c.Name).luth"
        $base  = @($Project, '--scene', $scene, '--width', '640', '--height', '360', '--set', 'harness.sky=0')
        $ref   = "$Out\$($c.Name).pt.hdr"; $refF = "$Out\$($c.Name).pt.pfm"
        $c1 = Invoke-Shot ($base + @('--reference', '--frames', '4', '--spp', "$Spp", '--hdr', $ref)) "$Out\$($c.Name).pt.log"
        if ($c.Roi) { $null = Invoke-Shot ($base + @('--reference', '--frames', '4', '--spp', "$Spp", '--hdr', $refF)) "$Out\$($c.Name).ptf.log" }
        foreach ($v in @(@{ Tag = 'cache'; Set = @() }, @{ Tag = 'cache-off'; Set = @('--set', 'radianceCache.enabled=0') })) {
            $tag = "$($c.Name).$($v.Tag)"
            $c2 = Invoke-Shot ($base + $v.Set + @('--frames', '240', '--hdr', "$Out\$tag.pfm", '--metrics', "$Out\$tag.json",
                                                   '--shot', "$Out\$tag.png")) "$Out\$tag.log"
            $null = Invoke-Shot ($base + $v.Set + @('--frames', '240', '--hdr', "$Out\$tag.hdr", '--compare', $ref,
                                                    '--metrics', "$Out\$tag.json")) "$Out\$tag.cmp.log"
            $m = Read-Json "$Out\$tag.json"
            $ratio = if ($m) { $m.meanLumRatio } else { $null }
            $metric = 'raster/PT mean lum'
            if ($c.Roi) {
                $rt = Roi-Lum "$Out\$tag.pfm" @($c.Roi); $rp = Roi-Lum $refF @($c.Roi)
                $ratio = if ($rp[0].meanLum -gt 0) { $rt[0].meanLum / $rp[0].meanLum } else { $null }
                $metric = "raster/PT far-end ROI lum"
            }
            $within = ($ratio -ne $null) -and [math]::Abs($ratio - 1) -le $c.Gate
            # The mirror's control must fail; the leak's control only records (a missing bounce darkens it).
            $ok     = if ($v.Tag -eq 'cache') { $within } elseif ($c.Roi) { $ratio -ne $null } else { ($ratio -ne $null) -and -not $within }
            $target = if ($v.Tag -eq 'cache') { "1+/-$($c.Gate)" } elseif ($c.Roi) { 'record' } else { "outside 1+/-$($c.Gate)" }
            Add-Row 'cache' "$($c.Name) $($v.Tag)" $metric ($(if ($ratio -ne $null) { [math]::Round($ratio, 4) } else { $null })) $target (Status-For ([math]::Max($c1, $c2)) $ok) ("relMSE {0:N4}" -f $m.relMSE)
        }
    }

    # Cost on the test scenes: GPU span with and without the cache (record) and the cache's own passes. Not in Debug: its
    # CPU takes over a second per Bistro frame, the idle GPU clocks down and the same passes read three times as long.
    if ($Config -eq 'Debug') {
        Add-Row 'cache' 'Sponza, Bistro 1080p' 'update + resolve GPU ms' 'n/a' '<=1.0' 'n/a' 'timed with -Config Release only'
    }
    elseif (Test-Path $TestProject) {
        $tScenes = Join-Path (Split-Path -Parent $TestProject) 'assets\scenes'
        foreach ($sc in 'Sponza.luth', 'Bistro.luth') {
            $nm = [IO.Path]::GetFileNameWithoutExtension($sc)
            $spans = @{}
            $code = 0
            foreach ($v in @(@{ Tag = 'on'; Set = @() }, @{ Tag = 'off'; Set = @('--set', 'radianceCache.enabled=0') })) {
                $tag = "$nm.cost-$($v.Tag)"
                $code = [math]::Max($code, (Invoke-Shot (@($TestProject, '--scene', (Join-Path $tScenes $sc), '--width', '1920', '--height', '1080',
                                       '--set', 'renderMode=0', '--frames', '96', '--timing', "$Out\$tag.json",
                                       '--shot', "$Out\$tag.png") + $v.Set) "$Out\$tag.log"))
                $t = Read-Json "$Out\$tag.json"
                if ($t) { $spans[$v.Tag] = $t }
            }
            $codeOn = 0
            if (-not ($spans.on -and $spans.off)) {
                Add-Row 'cache' "$nm 1080p" "update + resolve GPU ms ($Config)" $null '<=1.0' 'VOID(no timing)'
            }
            else {
                $cachePasses = 0.0
                foreach ($p in @($spans.on.passes)) { if ($p.name -like 'RadianceCache*') { $cachePasses += $p.meanMs } }
                Add-Row 'cache' "$nm 1080p" "update + resolve GPU ms ($Config)" ([math]::Round($cachePasses, 3)) '<=1.0' (Status-For $code ($cachePasses -le 1.0))
                Add-Row 'cache' "$nm 1080p" "GPU span on - off ms ($Config)" ([math]::Round($spans.on.frames.gpuSpanMs.mean - $spans.off.frames.gpuSpanMs.mean, 2)) 'record' (Status-For $code $true) ("on {0:N2} off {1:N2}" -f $spans.on.frames.gpuSpanMs.mean, $spans.off.frames.gpuSpanMs.mean)
            }
        }
    }
}

# GPU-bound soak: the Bistro with its small emissive triangles cut (that removes the CPU bottleneck), repeated, because a
# fault here shows only in some runs. An exploding ReSTIR DI weight puts the whole specular energy into its firefly
# clamp (99.99%; a healthy frame's lone fireflies stay under 60%) and leaves pixels far above any emitter in view.
# Release only: Debug is CPU-bound and would pass without testing anything.
if ($Suites -contains 'soak' -and $Config -ne 'Release') {
    Add-Row 'soak' 'Bistro 1080p' 'GPU-bound run' $null '-Config Release' "VOID($Config is CPU-bound)"
}
elseif ($Suites -contains 'soak' -and (Test-Path $TestProject)) {
    $worstClamp = $null; $worstMax = 0.0; $over = 0; $code = 0
    for ($i = 0; $i -lt $SoakRuns; $i++) {
        $tag = "Bistro.soak-$i"
        Remove-Item "$Out\$tag.pfm" -ErrorAction SilentlyContinue
        $code = [math]::Max($code, (Invoke-Shot @($TestProject, '--scene', (Join-Path $testScenes 'Bistro.luth'), '--width', '1920',
                '--height', '1080', '--frames', '200', '--set', 'renderMode=0', '--set', 'emissiveLights.minPowerLum=0.02',
                '--set', 'restirDi.halfResolution=1', '--hdr', "$Out\$tag.pfm", '--shot', "$Out\$tag.png") "$Out\$tag.log"))
        $hit = Select-String -Path "$Out\$tag.log" -Pattern 'clamped energy DI-spec ([0-9.]+)%' | Select-Object -Last 1
        if (-not $hit -or -not (Test-Path "$Out\$tag.pfm")) { $code = [math]::Max($code, 1); continue }
        $worstClamp = [math]::Max([double]$worstClamp, [double]$hit.Matches[0].Groups[1].Value)
        $peak = (& python $hdrStats --peak "$Out\$tag.pfm" 1e7) | ConvertFrom-Json
        $worstMax = [math]::Max($worstMax, $peak.max); $over += $peak.over
    }
    $note = "$SoakRuns runs, $Config"
    Add-Row 'soak' 'Bistro 1080p' 'DI specular energy clamped, worst run %' $worstClamp '<=90' (Status-For $code ($worstClamp -ne $null -and $worstClamp -le 90)) $note
    Add-Row 'soak' 'Bistro 1080p' 'pixels over 1e7 nits, all runs' $over '0' (Status-For $code ($over -eq 0)) ("max {0:E2} nits" -f $worstMax)
}

# Static temporal noise, two views of it: post-TAA (what reaches bloom and the display) and pre-TAA with jitter off
# (denoiser noise alone, without the jitter's edge aliasing that TAA is meant to integrate).
if ($Suites -contains 'temporal' -and (Test-Path $TestProject)) {
    foreach ($s in $scenes) {
        foreach ($v in @(@{ Tag = 'post';     Args = @('--seq-post-taa');              Metric = 'post-TAA per-pixel CoV (mean)' },
                         @{ Tag = 'nojitter'; Args = @('--set', 'harness.jitter=0');   Metric = 'pre-TAA jitter-off CoV (mean)' })) {
            $tag = "$($s.Name).temporal.$($v.Tag)"
            $code = Invoke-Shot (@($TestProject, '--scene', (Join-Path $testScenes $s.Scene), '--width', "$SceneWidth",
                                  '--height', "$SceneHeight", '--frames', '48', '--sequence', "$Out\$tag.json",
                                  '--seq-frames', '60') + $v.Args + $sceneCommon + $rasterOnly) "$Out\$tag.log"
            $j = Read-Json "$Out\$tag.json"
            $val = if ($j) { [math]::Round($j.temporalCoV.mean, 4) } else { $null }
            Add-Row 'temporal' $tag $v.Metric $val 'record' (Status-For $code ($j -ne $null)) ("p95 {0:N4}" -f $j.temporalCoV.p95)
        }
    }
}

# ---- Reconstruction: the measurements the extent split, the upscalers and NRD are gated on ----
# Zero motion: a static view's motion vectors must be zero at every jitter phase (de-jittered at the source); the
# control keeps the previous jitter in them and must fail. Frozen accumulation (--accumulate) must be reproducible.
# Ghost frames (ghost.py): a camera move without a reset scored against the frame-aligned run that resets at the
# destination; a self-comparison scores 0. The TAA rows run without GI: a GI trail behind the move would count as theirs.
if ($Suites -contains 'reconstruct') {
    $rDir = Join-Path $Out 'reconstruct'
    New-Item -ItemType Directory -Force $rDir | Out-Null
    $helmet = Join-Path $sceneDir 'smoke_helmet.luth'
    $rw = 320; $rh = 240

    function Mv-MaxPx([string] $tag, [string[]] $extra) {
        $log = "$rDir\$tag.log"
        $c = Invoke-Shot (@($Project, '--scene', $helmet, '--width', "$rw", '--height', "$rh", '--frames', '40',
                            '--set', 'renderMode=0', '--hdr', "$rDir\$tag.pfm", '--dump', "SlimMotion=$rDir\$tag.mv.hdr") + $extra) $log
        $m = Select-String -Path $log -Pattern "dump 'SlimMotion'.*maxAbs \(([^,]+), ([^,]+)," | Select-Object -Last 1
        $v = if ($m) { [math]::Max([double]$m.Matches[0].Groups[1].Value * $rw / 2, [double]$m.Matches[0].Groups[2].Value * $rh / 2) } else { $null }
        return @{ code = $c; px = $v }
    }
    $mv = Mv-MaxPx 'zero_motion' @()
    $mvc = Mv-MaxPx 'zero_motion.control' @('--set', 'harness.jitterMvControl=1')
    Add-Row 'reconstruct' 'zero motion, static view' 'max |mv| px' $mv.px '<1e-3' (Status-For $mv.code ($null -ne $mv.px -and $mv.px -lt 1e-3))
    Add-Row 'reconstruct' 'zero motion control: jitter kept in MV' 'max |mv| px' $mvc.px '>0.05' (Status-For $mvc.code ($null -ne $mvc.px -and $mvc.px -gt 0.05))

    $acc = @($Project, '--scene', $helmet, '--width', "$rw", '--height', "$rh", '--frames', '16', '--set', 'renderMode=0',
             '--hdr-exposed', '--accumulate', '64')
    $ca = Invoke-Shot ($acc + @('--hdr', "$rDir\accum_a.pfm")) "$rDir\accum_a.log"
    $cb = Invoke-Shot ($acc + @('--hdr', "$rDir\accum_b.pfm", '--compare', "$rDir\accum_a.pfm", '--metrics', "$rDir\accum_b.json")) "$rDir\accum_b.log"
    $am = Read-Json "$rDir\accum_b.json"
    $av = if ($am) { $am.relMSE }; $aNote = ''
    if ($av -gt 1e-6) {
        # About one run in ten deviates on the GPU (arch/capture-harness.md): a third one shows whether the first two disagree
        # for that reason. It has to agree with one of them.
        $aNote = "first pair {0:E1}" -f $av
        foreach ($o in 'accum_a', 'accum_b') {
            $cb = [math]::Max($cb, (Invoke-Shot ($acc + @('--hdr', "$rDir\accum_c.pfm", '--compare', "$rDir\$o.pfm", '--metrics', "$rDir\accum_c.json")) "$rDir\accum_c.log"))
            $am = Read-Json "$rDir\accum_c.json"
            if ($am) { $av = [math]::Min($av, $am.relMSE) }
        }
    }
    Add-Row 'reconstruct' 'accumulate 64: two runs agree' 'relMSE' $av '<=1e-6' (Status-For ([math]::Max($ca, $cb)) ($null -ne $av -and $av -le 1e-6)) $aNote

    $ghostPy = Join-Path $PSScriptRoot 'ghost.py'
    $gScene  = Join-Path $sceneDir 'qa_history_a.luth'
    $gCam    = '2.6,1.4,3.2,-1.0,0.6,-1.5,55'
    function Run-Ghost([string] $tag, [string[]] $extra) {
        $dir = Join-Path $rDir $tag
        if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
        New-Item -ItemType Directory -Force $dir | Out-Null
        $c = Invoke-Shot (@($Project, '--scene', $gScene, '--width', "$rw", '--height', "$rh", '--frames', '32', '--seq-frames', '40',
                            '--seq-post-taa', '--seq-dump', $dir, '--seq-dump-from', '8', '--set', 'renderMode=0',
                            '--set', 'radianceCache.enabled=0', '--sequence', "$dir\seq.json") + $extra) "$dir\run.log"
        return @{ code = $c; dir = $dir }
    }
    function Ghost-Frames($run, $ref) {
        $j = (& python $ghostPy $run.dir $ref.dir 10 '0.5,0.5,2' 0.005) | ConvertFrom-Json   # whole frame
        return $j.ghostFrames
    }
    $noGi  = @('--set', 'restirGi.enabled=0')
    $gRef  = Run-Ghost 'ghost.ref'  (@('--seq-event', "10:cut:$gCam") + $noGi)
    $gRun  = Run-Ghost 'ghost.move' (@('--seq-event', "10:move:$gCam") + $noGi)
    $slow  = $noGi + @('--set', 'harness.taaNoClip=1')
    $gCtl  = Run-Ghost 'ghost.ctl'     (@('--seq-event', "10:move:$gCam") + $slow)
    $gCtlR = Run-Ghost 'ghost.ctl.ref' (@('--seq-event', "10:cut:$gCam") + $slow)
    $gAllR = Run-Ghost 'ghost.all.ref'  @('--seq-event', "10:cut:$gCam")
    $gAll  = Run-Ghost 'ghost.all.move' @('--seq-event', "10:move:$gCam")
    $gCode = [math]::Max([math]::Max($gRef.code, $gRun.code), [math]::Max($gCtl.code, $gCtlR.code))
    $gSelf = Ghost-Frames $gRef $gRef
    Add-Row 'reconstruct' 'ghost metric: self' 'ghost frames' $gSelf '0' (Status-For $gCode ($gSelf -eq 0))
    $gMove = Ghost-Frames $gRun $gRef
    Add-Row 'reconstruct' 'ghost: camera move, TAA' 'ghost frames' $gMove '<=1' (Status-For $gCode ($null -ne $gMove -and $gMove -le 1))
    $gC = Ghost-Frames $gCtl $gCtlR
    Add-Row 'reconstruct' 'ghost control: TAA history unclamped' 'ghost frames' $gC '>=5' (Status-For $gCode ($gC -ge 5))
    $gA = Ghost-Frames $gAll $gAllR
    Add-Row 'reconstruct' 'ghost: camera move, GI on' 'ghost frames' $gA '<=1' (Status-For ([math]::Max($gAll.code, $gAllR.code)) ($null -ne $gA -and $gA -le 1))

    # Presets: the motion dump is internal-sized, so its NDC maximum is scaled by the output extent (an upper bound).
    foreach ($p in @(@{ N = 'Quality'; V = 1 }, @{ N = 'Balanced'; V = 2 }, @{ N = 'Performance'; V = 3 })) {
        $m = Mv-MaxPx "zero_motion.$($p.N)" @('--set', "upscaler.preset=$($p.V)")
        Add-Row 'reconstruct' "zero motion, $($p.N)" 'max |mv| px' $m.px '<1e-3' (Status-For $m.code ($null -ne $m.px -and $m.px -lt 1e-3))
    }

    # Preset switch inside a run against the same run resetting at that frame in the destination preset.
    $hist = @('--set', 'upscaler.preset=0', '--seq-event', '10:set:upscaler.preset=1')
    $pa = Run-Ghost 'preset.A' $hist
    $pb = Run-Ghost 'preset.B' @('--set', 'upscaler.preset=1', '--seq-event', '10:reset')
    $pj = (& python (Join-Path $PSScriptRoot 'seq_compare.py') $pa.dir $pb.dir 11 28) | ConvertFrom-Json
    $pv = if ($pj -and $pj.relMSE.Count) { ($pj.relMSE | Measure-Object -Maximum).Maximum } else { $null }
    Add-Row 'reconstruct' 'preset switch == reset at destination' 'max relMSE' $pv '<=1e-6' (Status-For ([math]::Max($pa.code, $pb.code)) ($null -ne $pv -and $pv -le 1e-6))

    # Reactive mask: the camera moves past a glass block refracting emissive bars; the bars do not follow the block's
    # motion vectors. Scored inside the glass against the run that resets at the destination.
    $gs = Join-Path $sceneDir 'qa_glass_motion.luth'
    $groi = ((Get-Content (Join-Path $PSScriptRoot 'fixtures\qa_glass_rois.json') -Raw | ConvertFrom-Json).rois.qa_glass_motion.glass) -join ','
    $gcam = '0.12,1.0,4.5,0.12,1.0,0.0,40'
    $rf = @{}
    foreach ($v in @(@{ N = 'on'; S = 'upscaler.reactiveMask=1' }, @{ N = 'off'; S = 'upscaler.reactiveMask=0' })) {
        $runs = @{}
        foreach ($e in 'move', 'cut') {
            $dir = Join-Path $rDir "reactive.$($v.N).$e"
            if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
            New-Item -ItemType Directory -Force $dir | Out-Null
            $c = Invoke-Shot @($Project, '--scene', $gs, '--width', "$rw", '--height', "$rh", '--frames', '32', '--seq-frames', '40',
                               '--seq-post-taa', '--seq-dump', $dir, '--seq-dump-from', '8', '--set', 'renderMode=0', '--set', $v.S,
                               '--sequence', "$dir\seq.json", '--seq-event', "10:${e}:$gcam") "$dir\run.log"
            $runs[$e] = @{ code = $c; dir = $dir }
        }
        $j = (& python $ghostPy $runs.move.dir $runs.cut.dir 10 $groi) | ConvertFrom-Json
        $rf[$v.N] = @{ f = $j.ghostFrames; code = [math]::Max($runs.move.code, $runs.cut.code) }
    }
    Add-Row 'reconstruct' 'reactive mask off: refracted bars ghost (control)' 'ghost frames' $rf.off.f '>=2' (Status-For $rf.off.code ($rf.off.f -ge 2))
    Add-Row 'reconstruct' 'reactive mask on' 'ghost frames' $rf.on.f '<= half of off' (Status-For $rf.on.code ($null -ne $rf.on.f -and 2 * $rf.on.f -le $rf.off.f))

    # A light about a pixel and a half wide crosses a plain wall at 1.5 px a frame: none of it may stay behind. At Performance
    # it is thinner than a texel, so where it rested may stay lit for as many frames as it used to be missed (scored after).
    $mvScene = Join-Path $sceneDir 'qa_moving_light.luth'
    $walk = @(); for ($i = 4; $i -lt 44; $i++) { $walk += @('--seq-event', ("{0}:warp:Light,{1},1,0" -f $i, (-1.0 + 0.02 * ($i - 3)).ToString('0.####', [cultureinfo]::InvariantCulture))) }
    $focal = ($rh / 2) / [math]::Tan(20 * [math]::PI / 180)
    foreach ($v in @(@{ N = 'Native'; A = @() }, @{ N = 'Quality'; A = @('--set', 'upscaler.preset=1') }, @{ N = 'Performance'; A = @('--set', 'upscaler.preset=3'); Skip = 20; Max = 0.05 },
                     @{ N = 'control: history unclamped'; A = @('--set', 'harness.taaNoClip=1'); Ctl = $true })) {
        $dir = Join-Path $rDir "trail.$($v.N.Split(':')[0])"
        if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
        New-Item -ItemType Directory -Force $dir | Out-Null
        $c = Invoke-Shot (@($Project, '--scene', $mvScene, '--width', "$rw", '--height', "$rh", '--frames', '32', '--seq-frames', '48', '--seq-post-taa',
                            '--seq-dump', $dir, '--set', 'renderMode=0', '--set', 'harness.emissive=30', '--sequence', "$dir\seq.json") + $walk + $v.A) "$dir\run.log"
        $j = (& python (Join-Path $PSScriptRoot 'trail.py') $dir 4 43 -1.0 0.02 $focal $(if ($v.Skip) { $v.Skip } else { 8 })) | ConvertFrom-Json
        $max = if ($v.Max) { $v.Max } else { 0.02 }
        $ok = $null -ne $j -and $j.rest -gt 0 -and $(if ($v.Ctl) { $j.worst -ge 0.2 } else { $j.worst -le $max })
        Add-Row 'reconstruct' "moving light, $($v.N)" 'energy left behind, worst frame' $(if ($j) { [math]::Round($j.worst, 4) }) $(if ($v.Ctl) { '>=0.2' } else { "<=$max" }) (Status-For $c $ok) $(if ($j) { 'energy moving / at rest {0:N2}' -f $j.moving })
    }

    # The camera travels sideways past bright, thin things (candles, a string-light bulb), one step a frame. The frame that
    # shows step 30 is scored against a 64-phase accumulation at that pose, three seeds averaged: one seed is +/- 50 %. The
    # control lets motion change nothing (holds and linear blend stay): the candles then smear over the panel behind them.
    # Quality has 1 / 2.25 of the samples and texels 2.25 times as large, so its limit is 2.25 times Legacy's, which only
    # runs at Native; the bulb is recorded there (one seed reads 9, another 22).
    # The window is the noise of flat glass: the reactive mask must not throw away the samples of what shows through it.
    if (Test-Path $TestProject) {
        $roiPy = Join-Path $PSScriptRoot 'roi_relmse.py'
        $inv = [cultureinfo]::InvariantCulture
        foreach ($s in @(@{ N = 'Dimitrescu candles'; Scene = 'Dimitrescu_MainHall.luth'; Eye = @(-69.826752, -6.193526, -28.981255); Yaw = -85.310646; Pitch = 0.0; Fov = 45.0; Step = 0.02; Turn = 0.0; Roi = '0.2292,0.4111,0.0741'; Control = 10 },
                         @{ N = 'Bistro bulb'; Scene = 'Bistro.luth'; Eye = @(-26.430773, 3.156161, 11.170342); Yaw = -106.616141; Pitch = -1.830322; Fov = 88.507156; Step = 0.01; Turn = 0.2; Roi = '0.5750,0.3444,0.0444'; Window = '0.2083,0.5037,0.0296' })) {
            function Pan-Camera([int] $i) {
                $y = ($s.Yaw + $s.Turn * $i) * [math]::PI / 180; $p = $s.Pitch * [math]::PI / 180
                $f = @((-[math]::Sin($y) * [math]::Cos($p)), [math]::Sin($p), (-[math]::Cos($y) * [math]::Cos($p)))
                $e = @(($s.Eye[0] + [math]::Cos($y) * $s.Step * $i), $s.Eye[1], ($s.Eye[2] - [math]::Sin($y) * $s.Step * $i))
                return (@($e[0], $e[1], $e[2], ($e[0] + $f[0]), ($e[1] + $f[1]), ($e[2] + $f[2]), $s.Fov) | ForEach-Object { $_.ToString('0.######', $inv) }) -join ','
            }
            $tag  = "$rDir\pan.$($s.N.Split(' ')[0])"
            $base = @($TestProject, '--scene', (Join-Path $testScenes $s.Scene), '--width', "$SceneWidth", '--height', "$SceneHeight") + $sceneCommon + $rasterOnly
            $cr = Invoke-Shot ($base + @('--camera', (Pan-Camera 30), '--frames', '48', '--accumulate', '64', '--hdr', "$tag.ref.pfm")) "$tag.ref.log"
            $walk = @(); for ($i = 1; $i -le 31; $i++) { $walk += @('--seq-event', "$($i + 3):move:$(Pan-Camera $i)") }
            $e = @{}
            foreach ($v in @(@{ N = 'Legacy'; A = @('--set', 'upscaler.kernel=0'); Seeds = 3 }, @{ N = 'Native'; A = @(); Seeds = 3 },
                             @{ N = 'Quality'; A = @('--set', 'upscaler.preset=1'); Seeds = 3 }, @{ N = 'control'; A = @('--set', 'harness.taaHoldTrail=1'); Seeds = 1 })) {
                if ($v.N -eq 'control' -and -not $s.Control) { continue }
                $code = $cr; $roi = @(); $all = @(); $win = @()
                for ($salt = 0; $salt -lt $v.Seeds; $salt++) {
                    $dir = "$tag.$($v.N).$salt"
                    if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
                    New-Item -ItemType Directory -Force $dir | Out-Null
                    $c = Invoke-Shot ($base + @('--camera', (Pan-Camera 0), '--frames', '40', '--seq-frames', '35', '--seq-post-taa', '--seq-dump', $dir, '--seq-dump-from', '34',
                                                '--set', "harness.seedSalt=$salt", '--sequence', "$dir\seq.json") + $walk + $v.A) "$dir\run.log"
                    $code = [math]::Max($code, $c)
                    $f = "$dir\frame_034.pfm"
                    $j = if (Test-Path $f) { (& python $roiPy $f "$tag.ref.pfm" $s.Roi '0.5,0.5,2') | ConvertFrom-Json }
                    if (-not $j -or $null -eq $j[0] -or $null -eq $j[1]) { $code = [math]::Max($code, 1); continue }
                    $roi += $j[0]; $all += $j[1]
                    if ($s.Window) { $win += @((& python $roiPy '--median' $f "$tag.ref.pfm" $s.Window) | ConvertFrom-Json)[0] }
                }
                $mean = { param($l) if ($l.Count) { ($l | Measure-Object -Average).Average } }
                $e[$v.N] = @{ code = $code; roi = (& $mean $roi); all = (& $mean $all); win = (& $mean $win) }
            }
            foreach ($n in 'Native', 'Quality') {
                $code = [math]::Max($e[$n].code, $e.Legacy.code)
                $k   = if ($n -eq 'Quality') { 2.25 } else { 1.0 }
                $rec = $n -eq 'Quality' -and $s.Window
                $lim = $k * [double]$e.Legacy.roi
                Add-Row 'reconstruct' "$($s.N), camera moving, $n" 'relMSE' $(if ($e[$n].roi) { [math]::Round($e[$n].roi, 4) }) $(if ($rec) { 'record' } else { '<={0:N4}' -f $lim }) `
                    (Status-For $code ($null -ne $e[$n].roi -and ($rec -or $e[$n].roi -le $lim))) ("Legacy {0:N4}; whole image {1:N4}, Legacy {2:N4}" -f $e.Legacy.roi, $e[$n].all, $e.Legacy.all)
                if ($s.Window) {
                    $lim = $k * [double]$e.Legacy.win
                    Add-Row 'reconstruct' "Bistro window, camera moving, $n" 'median rel err^2' $(if ($e[$n].win) { [math]::Round($e[$n].win, 5) }) `
                        ('<={0:N5}' -f $lim) (Status-For $code ($null -ne $e[$n].win -and $e[$n].win -le $lim)) ('Legacy {0:N5}' -f $e.Legacy.win)
                }
            }
            if ($s.Control) {
                Add-Row 'reconstruct' "$($s.N), control: hold ignores motion" 'relMSE / Native' $(if ($e.Native.roi) { [math]::Round($e.control.roi / $e.Native.roi, 2) }) ">=$($s.Control)" `
                    (Status-For $e.control.code ($e.control.roi -ge $s.Control * $e.Native.roi))
            }
        }
    }

    # The kernel and the upscale against a frozen 64-phase accumulation at the output extent (same scene, TAA off). Gated on
    # the 99th percentile of the relative error: relMSE (in the notes) hangs on ten glints the 64 phases hit or miss. Half
    # a 3x3 blur puts Native above its limit on every scene, a whole one Quality.
    $views = @(@{ Name = 'smoke_helmet'; Proj = $Project; Path = $helmet })
    if (Test-Path $TestProject) { foreach ($s in $scenes) { $views += @{ Name = $s.Name; Proj = $TestProject; Path = (Join-Path $testScenes $s.Scene) } } }
    foreach ($s in $views) {
        $base = @($s.Proj, '--scene', $s.Path, '--width', "$SceneWidth", '--height', "$SceneHeight", '--frames', '48') + $sceneCommon + $rasterOnly
        $ref = "$rDir\$($s.Name).acc.pfm"
        $worst = Invoke-Shot ($base + @('--accumulate', '64', '--hdr', $ref)) "$rDir\$($s.Name).acc.log"
        $r = @{}
        foreach ($v in @(@{ N = 'legacy'; S = 'upscaler.kernel=0' }, @{ N = 'jittered'; S = 'upscaler.kernel=1' }, @{ N = 'quality'; S = 'upscaler.preset=1' })) {
            $f = "$rDir\$($s.Name).$($v.N)"
            $c = Invoke-Shot ($base + @('--set', $v.S, '--seq-post-taa', '--sequence', "$f.seq.json", '--seq-frames', '60', '--hdr', "$f.pfm",
                                        '--compare', $ref, '--metrics', "$f.json")) "$f.log"
            $m = Read-Json "$f.json"; $q = Read-Json "$f.seq.json"
            $r[$v.N] = @{ code = [math]::Max($c, $worst); mse = $(if ($m) { $m.relMSE }); p99 = $(if ($m) { $m.p99RelErr }); cov = $(if ($q) { $q.temporalCoV.mean }) }
        }
        $lp = [double]$r.legacy.p99; $pc = [math]::Max($r.jittered.code, $r.legacy.code); $qc = [math]::Max($r.quality.code, $r.legacy.code)
        Add-Row 'reconstruct' "$($s.Name): Native, Jittered vs accumulation" 'p99 rel err' $(if ($r.jittered.p99) { [math]::Round($r.jittered.p99, 4) }) ("<= Legacy's {0:N4}" -f $lp) `
            (Status-For $pc ($null -ne $r.jittered.p99 -and $r.jittered.p99 -le $lp)) ("relMSE {0:E2}, Legacy {1:E2}; CoV {2:N4}, Legacy {3:N4}" -f $r.jittered.mse, $r.legacy.mse, $r.jittered.cov, $r.legacy.cov)
        Add-Row 'reconstruct' "$($s.Name): Quality vs accumulation" 'p99 rel err' $(if ($r.quality.p99) { [math]::Round($r.quality.p99, 4) }) ("<= 2 x Legacy's = {0:N4}" -f (2 * $lp)) `
            (Status-For $qc ($null -ne $r.quality.p99 -and $r.quality.p99 -le 2 * $lp)) ("relMSE {0:E2}" -f $r.quality.mse)
        # Energy: what the resolve puts out against what it was given. Against its own input, because lighting itself shifts a
        # little with the internal extent; that shift is the second number. On Dimitrescu most of the loss sits in
        # about six pixels a frame above ten units: 3 to 4 % of the energy, +/- 1 % over 48 frames. So it gets 288 frames and 5 %.
        $glints = $s.Name -like 'Dimitrescu*'
        $eSeq = if ($glints) { 300 } else { 60 }; $eWin = $eSeq - 12; $eTol = if ($glints) { 0.05 } else { 0.03 }
        foreach ($e in @(@{ N = 'jittered'; L = 'Native'; A = @() }, @{ N = 'quality'; L = 'Quality'; A = @('--set', 'upscaler.preset=1') })) {
            $f = "$rDir\$($s.Name).$($e.N).in"
            $c = Invoke-Shot ($base + $e.A + @('--sequence', "$f.json", '--seq-frames', "$eSeq")) "$f.log"
            $postJson = "$rDir\$($s.Name).$($e.N).seq.json"
            if ($glints) {
                $postJson = "$rDir\$($s.Name).$($e.N).out.json"
                $c = [math]::Max($c, (Invoke-Shot ($base + $e.A + @('--seq-post-taa', '--sequence', $postJson, '--seq-frames', "$eSeq")) "$postJson.log"))
            }
            $in = Read-Json "$f.json"; $post = Read-Json $postJson
            $mi = if ($in) { ($in.frames | Select-Object -Last $eWin | Measure-Object -Average).Average }
            $mo = if ($post) { ($post.frames | Select-Object -Last $eWin | Measure-Object -Average).Average }
            $x = if ($mi) { [math]::Round($mo / $mi, 4) } else { $null }
            $m = Read-Json "$rDir\$($s.Name).$($e.N).json"
            Add-Row 'reconstruct' "$($s.Name): $($e.L) energy" 'mean out / in' $x "1 +/- $eTol" (Status-For ([math]::Max($c, $r[$e.N].code)) ($null -ne $x -and [math]::Abs($x - 1) -le $eTol)) `
                $(if ($m) { 'final frame vs accumulation {0:N4}' -f $m.meanLumRatio })
            if ($glints -and $e.N -eq 'quality') {
                $c = Invoke-Shot ($base + $e.A + @('--set', 'harness.taaNoHold=1', '--seq-post-taa', '--sequence', "$f.ctl.json", '--seq-frames', "$eSeq")) "$f.ctl.log"
                $ctl = Read-Json "$f.ctl.json"
                $y = if ($ctl -and $mi) { [math]::Round(($ctl.frames | Select-Object -Last $eWin | Measure-Object -Average).Average / $mi, 4) } else { $null }
                Add-Row 'reconstruct' "$($s.Name): Quality energy control, no highlight hold" 'mean out / in' $y '<0.95' (Status-For $c ($null -ne $y -and $y -lt 0.95))
            }
        }
        Add-Row 'reconstruct' "$($s.Name): Quality flicker" 'post-TAA CoV / Native' $(if ($r.jittered.cov) { [math]::Round($r.quality.cov / $r.jittered.cov, 3) }) '<=1.25' `
            (Status-For $r.quality.code ($r.quality.cov -le 1.25 * $r.jittered.cov))
    }
}

# ---- Auto exposure: meter, adaptation, and a pre-exposure that moves under the histories ----
if ($Suites -contains 'exposure') {
    $grey = 0.18 * 1.2
    $card = @($Project, '--scene', (Join-Path $sceneDir 'qa_exposure_card.luth'), '--width', '320', '--height', '240', '--frames', '12')
    function Last-EV($j) { if ($j) { return [double]$j.exposure.adaptedEV100[-1] } else { return [double]::NaN } }
    function Fresh-Seq([string[]] $argv, [string] $tag) {
        Remove-Item "$Out\$tag.json", "$Out\$tag.ldr.json" -ErrorAction SilentlyContinue
        $c = Invoke-Shot ($argv + @('--sequence', "$Out\$tag.json")) "$Out\$tag.log"
        return [pscustomobject]@{ Code = $c; Json = (Read-Json "$Out\$tag.json") }
    }

    # Calibration: a uniform card of luminance L must put the eye at log2(L / 0.216) and show as AgX(0.18).
    foreach ($L in 1, 10, 100) {
        $tag  = "exposure_card_$L"
        $r    = Fresh-Seq ($card + @('--set', "harness.emissive=$L", '--seq-frames', '2', '--ldr-metrics', "$Out\$tag.ldr.json")) $tag
        $want = [math]::Log($L / $grey, 2)
        $ev   = Last-EV $r.Json
        Add-Row 'exposure' "grey card, $L nit" 'adapted EV100 - log2(L / 0.216)' ([math]::Round($ev - $want, 4)) '+/-0.05' (Status-For $r.Code ([math]::Abs($ev - $want) -le 0.05))
        $ldr  = Read-Json "$Out\$tag.ldr.json"
        $code = if ($ldr) { [double]$ldr.meanCode[1] } else { [double]::NaN }
        Add-Row 'exposure' "grey card, $L nit" 'display code' ([math]::Round($code, 2)) '127+/-2' (Status-For $r.Code ([math]::Abs($code - 127) -le 2))
    }
    # The meter divides the pre-exposure out, and black or broken pixels do not count.
    foreach ($v in @(@{ Tag = 'pre-exposure x4'; Set = 'harness.evOffset=-2' }, @{ Tag = 'pre-exposure x1/4'; Set = 'harness.evOffset=2' },
                     @{ Tag = 'NaN block'; Set = 'harness.injectNonFinite=1' }, @{ Tag = 'Inf block'; Set = 'harness.injectNonFinite=2' },
                     @{ Tag = 'NaN block, TAA off'; Set = 'harness.injectNonFinite=1'; Extra = @('--set', 'postProcess.taaEnabled=0') })) {
        $r  = Fresh-Seq ($card + @('--set', $v.Set, '--seq-frames', '2') + @($v.Extra | Where-Object { $_ })) "exposure_card_$($v.Tag -replace '[^a-zA-Z0-9]', '_')"
        $ev = Last-EV $r.Json
        $d  = $ev - [math]::Log(1 / $grey, 2)
        Add-Row 'exposure' "grey card, $($v.Tag)" 'adapted EV100 - log2(L / 0.216)' ([math]::Round($d, 4)) '+/-0.05' (Status-For $r.Code ([math]::Abs($d) -le 0.05))
    }

    # Percentiles on real images: the meter against an exact sort of the image it read.
    $metered = @(@{ Name = 'smoke_helmet'; Args = @($Project, '--scene', (Join-Path $sceneDir 'smoke_helmet.luth')) })
    if (Test-Path $TestProject) {
        foreach ($s in $scenes) { $metered += @{ Name = $s.Name; Args = @($TestProject, '--scene', (Join-Path $testScenes $s.Scene), '--set', 'renderMode=0') } }
    }
    foreach ($m in $metered) {
        foreach ($p in @(@(10, 90), @(80, 98))) {
            $tag = "exposure_meter_$($m.Name)_$($p[0])"
            Remove-Item "$Out\$tag.pfm" -ErrorAction SilentlyContinue
            $r = Fresh-Seq ($m.Args + @('--width', '640', '--height', '360', '--frames', '32', '--seq-frames', '1', '--seq-post-taa',
                                        '--hdr', "$Out\$tag.pfm", '--shot', "$Out\$tag.png", '--set', 'scene:environment.exposure.mode=Auto',
                                        '--set', "scene:environment.exposure.lowPercent=$($p[0])",
                                        '--set', "scene:environment.exposure.highPercent=$($p[1])")) $tag
            $x = if (Test-Path "$Out\$tag.pfm") { (& python (Join-Path $PSScriptRoot 'exposure_meter.py') "$Out\$tag.pfm" $p[0] $p[1]) | ConvertFrom-Json } else { $null }
            $d = if ($r.Json -and $x) { [double]$r.Json.exposure.targetEV100[-1] - $x.targetEV100 } else { [double]::NaN }
            Add-Row 'exposure' "$($m.Name), $($p[0]) to $($p[1]) %" 'target EV100 - exact percentile mean' ([math]::Round($d, 4)) '+/-0.05' `
                (Status-For $r.Code ([math]::Abs($d) -le 0.05)) ("EV {0:N2}, untrimmed {1:N2}" -f $x.targetEV100, $x.untrimmedEV100)
        }
    }

    # Adaptation speed: the floor drops six stops and comes back. Frames to 90 % of the change, whatever the frame rate.
    $plain = @('--set', 'restirGi.enabled=0', '--set', 'restirDi.enabled=0', '--set', 'reflections.enabled=0')
    $step  = @($Project, '--scene', (Join-Path $sceneDir 'qa_exposure_step.luth'), '--width', '320', '--height', '240', '--frames', '24') + $plain
    foreach ($fps in 60, 30) {
        $on = 10 + 5 * $fps
        $r  = Fresh-Seq ($step + @('--time-step', "$(1.0 / $fps)", '--seq-frames', "$($on + 2 * $fps)", '--seq-event', '10:sun-off', '--seq-event', "${on}:sun-on")) "exposure_step_$fps"
        foreach ($e in @(@{ Tag = 'darker'; From = 10; Speed = 1.0 }, @{ Tag = 'brighter'; From = $on; Speed = 3.0 })) {
            $n = [double]::NaN
            if ($r.Json) {
                $a = $r.Json.exposure.adaptedEV100; $t = $r.Json.exposure.targetEV100
                $start = [double]$a[$e.From]; $goal = [double]$t[$e.From + 30]
                for ($f = $e.From + 1; $f -lt $a.Count; $f++) {
                    $done = ($a[$f] - $start) / ($goal - $start)
                    if ($done -lt 0.9) { continue }
                    $before = ($a[$f - 1] - $start) / ($goal - $start)
                    $n = ($f - 1 - $e.From) + (0.9 - $before) / ($done - $before)
                    break
                }
            }
            $want = [math]::Log(10) / $e.Speed * $fps
            Add-Row 'exposure' "step, $($e.Tag), $fps fps" 'frames to 90 %' ([math]::Round($n, 1)) ("{0:N1} +/-10 %" -f $want) (Status-For $r.Code ([math]::Abs($n / $want - 1) -le 0.1))
        }
    }

    # A cut snaps the eye to the new view in the frame it resets; the same jump without a cut (control) has to adapt.
    foreach ($kind in 'cut', 'move') {
        $r = Fresh-Seq ($step + @('--set', 'harness.sun=0', '--time-step', "$(1.0 / 60)", '--seq-frames', '20', '--seq-event', "10:${kind}:0,4,0,0,4,40,45")) "exposure_$kind"
        $gap = [double]::NaN; $moved = $false
        if ($r.Json) {
            $a = $r.Json.exposure.adaptedEV100; $t = $r.Json.exposure.targetEV100
            for ($f = 11; $f -lt $t.Count; $f++) { if ([math]::Abs($t[$f] - $t[10]) -gt 3) { $gap = [math]::Abs($a[$f] - $t[$f]); $moved = $true; break } }
        }
        if ($kind -eq 'cut') { Add-Row 'exposure' 'camera cut' '|adapted - target| on the new view''s first frame' ([math]::Round($gap, 4)) '<=0.01' (Status-For $r.Code ($moved -and $gap -le 0.01)) }
        else { Add-Row 'exposure' 'camera jump without a cut (control)' '|adapted - target| on the new view''s first frame' ([math]::Round($gap, 4)) '>=3' (Status-For $r.Code ($moved -and $gap -ge 3)) }
    }

    # A reset onto a view with nothing to meter holds the eye; it does not fall back to the scene's EV100 (-0.26 here).
    $r = Fresh-Seq ($step + @('--set', 'harness.sun=0', '--seq-frames', '20', '--seq-event', '10:cut:0,4,0,0,30,1,30')) 'exposure_black'
    $d = [double]::NaN; $black = $false
    if ($r.Json) { $d = [math]::Abs((Last-EV $r.Json) - $r.Json.exposure.adaptedEV100[10]); $black = $r.Json.frames[-1] -eq 0 }
    Add-Row 'exposure' 'cut to a black view' '|adapted EV100 - before|' ([math]::Round($d, 4)) '<=0.01' (Status-For $r.Code ($black -and $d -le 0.01))

    # A resized view starts from the eye it had: its first pre-exposure is the old one, within the half-stop step.
    $r = Fresh-Seq ($step + @('--seq-frames', '20', '--seq-event', '10:resize:640x480')) 'exposure_resize'
    $d = [double]::NaN
    if ($r.Json) {
        $first = 11 + [array]::IndexOf(@($r.Json.resets | Select-Object -Skip 11 | ForEach-Object { ($_ -band 1) -ne 0 }), $true)
        if ($first -gt 10) { $d = [math]::Abs($r.Json.exposure.preExposureEV100[$first] - $r.Json.exposure.adaptedEV100[10]) }
    }
    Add-Row 'exposure' 'resize' '|first pre-exposure EV100 - eye before|' ([math]::Round($d, 4)) '<=0.5' (Status-For $r.Code ($d -le 0.5))

    # A path traced view must accumulate: its noisy first images meter darker, and every pre-exposure move restarts it.
    foreach ($v in @(@{ Tag = 'adapting'; Dt = "$(1.0 / 60)" }, @{ Tag = 'frozen clock'; Dt = '0' })) {
        $r = Fresh-Seq @($Project, '--scene', (Join-Path $sceneDir 'qa_emitters.luth'), '--width', '480', '--height', '270', '--frames', '24',
                         '--seq-frames', '120', '--time-step', $v.Dt, '--set', 'renderMode=1', '--set', 'scene:environment.exposure.mode=Auto') `
                       "exposure_pt_$($v.Tag -replace ' ', '_')"
        $n = -1
        if ($r.Json) { $n = 0; for ($f = 1; $f -lt 120; $f++) { if ($r.Json.ptSamples[$f] -lt $r.Json.ptSamples[$f - 1]) { $n++ } } }
        Add-Row 'exposure' "path traced, $($v.Tag)" 'restarts in 120 frames' $n '<=1' (Status-For $r.Code ($n -ge 0 -and $n -le 1))
    }

    # Adaptation is not a reset: while a biased eye drags the pre-exposure through several steps, the scene's radiance
    # (TAA, ReSTIR, denoisers, reflections, fog) must match the run that holds still.
    $emit = @($Project, '--scene', (Join-Path $sceneDir 'qa_emitters.luth'), '--width', '480', '--height', '270', '--frames', '24',
              '--seq-frames', '70', '--seq-post-taa', '--time-step', "$(1.0 / 60)", '--fog', 'on',
              '--set', 'scene:environment.fog.enabled=true', '--set', 'scene:environment.fog.extinction=0.05', '--set', 'scene:environment.exposure.mode=Auto',
              '--set', 'scene:environment.exposure.minEV100=-10', '--set', 'scene:environment.exposure.maxEV100=25',
              '--set', 'scene:environment.exposure.speedUp=6', '--set', 'scene:environment.exposure.speedDown=6')
    $hold = Fresh-Seq $emit 'exposure_hold'
    foreach ($b in 4, -4) {
        $r = Fresh-Seq ($emit + @('--seq-event', "10:set:scene:environment.exposure.bias=$b")) "exposure_drag_$b"
        $worst = [double]::NaN; $steps = 0; $resets = -1
        if ($r.Json -and $hold.Json) {
            $worst = 0.0; $resets = @($r.Json.resets | Select-Object -Skip 1 | Where-Object { $_ -ne 0 }).Count
            for ($f = 11; $f -lt 70; $f++) {
                $worst = [math]::Max($worst, [math]::Abs($r.Json.frames[$f] / $hold.Json.frames[$f] - 1))
                if ($r.Json.exposure.preExposureEV100[$f] -ne $r.Json.exposure.preExposureEV100[$f - 1]) { $steps++ }
            }
        }
        Add-Row 'exposure' "radiance while the eye moves $b stops" 'max |moving / still - 1|' ([math]::Round($worst, 5)) '<=0.01' `
            (Status-For ([math]::Max($hold.Code, $r.Code)) ($worst -le 0.01 -and $steps -ge 5 -and $resets -eq 0)) "$steps pre-exposure steps, $resets resets"
    }
}

# ---- Texture detail: how much of a fine texture reaches the image, and how much of it flickers in a slow pan ----
# detail.py scores 1 to 2 px detail against two path-traced references of different sample counts, so neither noise nor
# ringing counts as detail. shimmer.py follows surface points through a 0.4 px per frame turn. Both at 1080p after TAA, since
# the result depends on the footprint. The controls are the mip bias itself: none must lose the detail, two mips must flicker.
if ($Suites -contains 'detail') {
    $dDir = Join-Path $Out 'detail'
    New-Item -ItemType Directory -Force $dDir | Out-Null
    $inv = [cultureinfo]::InvariantCulture
    # A run without its image prints nothing: the caller sees $null, which passes no gate.
    function Detail-Score([string] $name, [string[]] $rois) {
        $f = @("$dDir\$name.ref0.pfm", "$dDir\$name.ref1.pfm")
        $imgs = @('on', 'off') | ForEach-Object { "$dDir\$name.$_.pfm" }
        foreach ($p in $f + $imgs) { if (-not (Test-Path $p)) { return $null } }
        return (& python (Join-Path $PSScriptRoot 'detail.py') @f @imgs @($rois | ForEach-Object { '--roi'; $_ })) | ConvertFrom-Json
    }
    $fixtureCam = @{ Eye = @(0.0, 2.25, 4.2); Fwd = @(-0.139173101, 0.0, -0.990268069); Fov = 50.0 }
    $sponzaCam  = @{ Eye = @(-6.5954857, 10.8791218, -0.6290613); Fwd = @(0.962776, -0.2697347, 0.0174446); Fov = 46.307045 }
    $cases = @(@{ N = 'fixture'; Base = @($Project, '--scene', (Join-Path $sceneDir 'qa_detail.luth')); Cam = $fixtureCam; Spp = @(1024, 256)
                  Rois = @(@{ N = 'sun'; R = '0.1,0.05,0.45,0.95'; Min = 0.5 }, @{ N = 'shade'; R = '0.55,0.05,0.95,0.95'; Min = 0.45 }); Turn = 0.022; Crawl = 0.25 })
    if (Test-Path $TestProject) {
        $cases += @{ N = 'Sponza'; Base = @($TestProject, '--scene', (Join-Path $testScenes 'Sponza.luth')); Cam = $sponzaCam; Spp = @(2048, 512)
                     Rois = @(@{ N = 'whole image'; R = '0,0,1,1'; Min = 0.36 }); Turn = 0.018 }
    } else { Add-Row 'detail' 'reference-scene project' 'path' $null $TestProject 'VOID(no test project)' }
    foreach ($s in $cases) {
        $base = $s.Base + @('--width', '1920', '--height', '1080') + $sceneCommon
        $code = 0
        for ($i = 0; $i -lt 2; $i++) {
            $f = "$dDir\$($s.N).ref$i.pfm"; Remove-Item $f -ErrorAction SilentlyContinue
            $code = [math]::Max($code, (Invoke-Shot ($base + @('--reference', '--frames', '8', '--spp', "$($s.Spp[$i])", '--hdr', $f)) "$f.log"))
        }
        foreach ($v in @(@{ N = 'on'; A = @() }, @{ N = 'off'; A = @('--set', 'upscaler.mipOffset=0') })) {
            $f = "$dDir\$($s.N).$($v.N)"; Remove-Item "$f.pfm" -ErrorAction SilentlyContinue
            $code = [math]::Max($code, (Invoke-Shot ($base + $rasterOnly + @('--frames', '96', '--seq-post-taa', '--seq-frames', '2', '--sequence', "$f.json",
                                                                             '--hdr', "$f.pfm", '--shot', "$f.png") + $v.A) "$f.log"))
        }
        $d = Detail-Score $s.N ($s.Rois | ForEach-Object { $_.R })
        for ($i = 0; $i -lt $s.Rois.Count; $i++) {
            $r = $s.Rois[$i]
            $on  = if ($d) { $d.images[0].fine[$i] }; $off = if ($d) { $d.images[1].fine[$i] }
            Add-Row 'detail' "$($s.N), $($r.N): detail at 1 to 2 px" 'share of the path tracer' $(if ($on) { [math]::Round($on, 3) }) ">=$($r.Min)" `
                (Status-For $code ($null -ne $on -and $on -ge $r.Min)) $(if ($d) { '2 to 6 px {0:N2}, without the mip bias {1:N2}' -f $d.images[0].mid[$i], $d.images[1].mid[$i] })
            Add-Row 'detail' "$($s.N), $($r.N): control, no mip bias" 'share of the path tracer' $(if ($off) { [math]::Round($off, 3) }) "<$($r.Min)" `
                (Status-For $code ($null -ne $off -and $off -lt $r.Min))
        }

        function Turn-Camera([int] $i) {
            $a = $s.Turn * $i * [math]::PI / 180; $f = $s.Cam.Fwd; $e = $s.Cam.Eye
            $g = @(($f[0] * [math]::Cos($a) + $f[2] * [math]::Sin($a)), $f[1], (-$f[0] * [math]::Sin($a) + $f[2] * [math]::Cos($a)))
            return (@($e[0], $e[1], $e[2], ($e[0] + 10 * $g[0]), ($e[1] + 10 * $g[1]), ($e[2] + 10 * $g[2]), $s.Cam.Fov) | ForEach-Object { $_.ToString('0.#######', $inv) }) -join ','
        }
        $walk = @(); for ($i = 1; $i -le 43; $i++) { $walk += @('--seq-event', "${i}:move:$(Turn-Camera $i)") }
        $e = @{}
        foreach ($v in @(@{ N = 'on'; A = @() }, @{ N = 'off'; A = @('--set', 'upscaler.mipOffset=0') }, @{ N = 'two mips'; A = @('--set', 'upscaler.mipOffset=-2') })) {
            $dir = "$dDir\$($s.N).turn.$($v.N)"
            if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
            New-Item -ItemType Directory -Force $dir | Out-Null
            $c = Invoke-Shot ($base + $rasterOnly + @('--camera', (Turn-Camera 0), '--frames', '64', '--seq-post-taa', '--seq-frames', '44', '--seq-dump', "`"$dir`"",
                                                      '--seq-dump-from', '20', '--sequence', "`"$dir\seq.json`"") + $walk + $v.A) "$dir\run.log"
            $j = if (Test-Path "$dir\frame_043.pfm") {
                (& python (Join-Path $PSScriptRoot 'shimmer.py') $dir $s.Turn.ToString($inv) (($s.Cam.Fwd | ForEach-Object { $_.ToString($inv) }) -join ',') $s.Cam.Fov.ToString($inv)) | ConvertFrom-Json
            }
            $e[$v.N] = @{ code = $c; crawl = $(if ($j) { $j.crawl }) }
        }
        # The fixture is noise free, so its flicker is the texture's own: it is scored in code values (one is invisible). On
        # Sponza the denoiser's noise leads, so there it is the rise over no bias.
        foreach ($n in 'on', 'two mips') {
            $ctl = $n -ne 'on'
            $max = if ($s.Crawl) { $s.Crawl } else { 1.1 }
            $x = if ($e.off.crawl -and $e[$n].crawl) { [math]::Round($(if ($s.Crawl) { $e[$n].crawl } else { $e[$n].crawl / $e.off.crawl }), 3) }
            Add-Row 'detail' "$($s.N): flicker in a slow turn$(if ($ctl) { ', control: two mips' })" $(if ($s.Crawl) { 'code values' } else { 'ratio to no mip bias' }) `
                $x $(if ($ctl) { ">$max" } else { "<=$max" }) (Status-For ([math]::Max($e.off.code, $e[$n].code)) ($null -ne $x -and $(if ($ctl) { $x -gt $max } else { $x -le $max }))) `
                $(if ($e.off.crawl) { '{0:N3} code values without' -f $e.off.crawl })
        }
    }
}

if ($Suites -contains 'scenes' -and (Test-Path $TestProject)) {
    foreach ($s in $scenes) {
        $scene = Join-Path $testScenes $s.Scene
        $base  = @($TestProject, '--scene', $scene, '--width', "$SceneWidth", '--height', "$SceneHeight") + $sceneCommon
        $ref   = "$Out\$($s.Name).pt.pfm"
        $c1 = Invoke-Shot ($base + @('--reference', '--frames', '8', '--spp', "$SceneSpp", '--hdr', $ref,
                                     '--shot', "$Out\$($s.Name).pt.png")) "$Out\$($s.Name).pt.log"
        $c2 = Invoke-Shot ($base + $rasterOnly + @('--frames', '160', '--hdr', "$Out\$($s.Name).raster.hdr", '--compare', $ref,
                                     '--metrics', "$Out\$($s.Name).json", '--error-map', "$Out\$($s.Name).err.png",
                                     '--shot', "$Out\$($s.Name).raster.png", '--timing', "$Out\$($s.Name).timing.json")) "$Out\$($s.Name).raster.log"
        $m = Read-Json "$Out\$($s.Name).json"
        $t = Read-Json "$Out\$($s.Name).timing.json"
        $code = [math]::Max($c1, $c2)
        if ($m) {
            Add-Row 'scene' "$($s.Name) ($($s.Kind))" 'raster/PT mean lum' ([math]::Round($m.meanLumRatio, 4)) '1+/-0.10' (Status-For $code ([math]::Abs($m.meanLumRatio - 1) -le 0.10))
            Add-Row 'scene' "$($s.Name) ($($s.Kind))" 'relMSE' ([math]::Round($m.relMSE, 4)) '<=0.05' (Status-For $code ($m.relMSE -le 0.05))
        }
        else { Add-Row 'scene' "$($s.Name) ($($s.Kind))" 'raster/PT mean lum, relMSE' $null 'present' 'VOID(no metrics)' }
        if ($t) {
            Add-Row 'scene' "$($s.Name) ($($s.Kind))" 'GPU span ms (Debug)' ([math]::Round($t.frames.gpuSpanMs.mean, 2)) 'record' (Status-For $code $true) ("CPU wall {0:N1} ms" -f $t.frames.wallMs.mean)
        }
    }

    # Per-source isolation on the semi-open scene: each source alone, raster against the path tracer.
    $s = $scenes[0]
    $scene = Join-Path $testScenes $s.Scene
    $isolations = @(
        @{ Tag = 'sun';      Set = @('harness.local=0', 'harness.emissive=0', 'harness.sky=0') },
        @{ Tag = 'sky';      Set = @('harness.sun=0', 'harness.local=0', 'harness.emissive=0') },
        @{ Tag = 'local';    Set = @('harness.sun=0', 'harness.emissive=0', 'harness.sky=0') },
        @{ Tag = 'emissive'; Set = @('harness.sun=0', 'harness.local=0', 'harness.sky=0') }
    )
    foreach ($iso in $isolations) {
        $sets = @(); foreach ($kv in $iso.Set) { $sets += @('--set', $kv) }
        $tag  = "$($s.Name).only-$($iso.Tag)"
        $base = @($TestProject, '--scene', $scene, '--width', "$SceneWidth", '--height', "$SceneHeight") + $sets + $sceneCommon
        $ref  = "$Out\$tag.pt.pfm"
        $c1 = Invoke-Shot ($base + @('--reference', '--frames', '8', '--spp', "$SceneSpp", '--hdr', $ref)) "$Out\$tag.pt.log"
        $c2 = Invoke-Shot ($base + $rasterOnly + @('--frames', '160', '--hdr', "$Out\$tag.raster.hdr", '--compare', $ref,
                                     '--metrics', "$Out\$tag.json")) "$Out\$tag.raster.log"
        $m = Read-Json "$Out\$tag.json"
        if ($m -and $m.refMeanLum -lt 1e-3 -and $m.testMeanLum -lt 1e-3) {
            # The scene has none of this source: both sides dark, and their ratio is noise over noise.
            Add-Row 'isolation' $tag 'raster/PT mean lum' 'n/a' '1+/-0.10' 'n/a' ("no such source (PT {0:N5}, raster {1:N5})" -f $m.refMeanLum, $m.testMeanLum)
        }
        elseif ($m) {
            Add-Row 'isolation' $tag 'raster/PT mean lum' ([math]::Round($m.meanLumRatio, 4)) '1+/-0.10' (Status-For ([math]::Max($c1, $c2)) ([math]::Abs($m.meanLumRatio - 1) -le 0.10)) ("PT mean {0:N4}" -f $m.refMeanLum)
        }
        else { Add-Row 'isolation' $tag 'raster/PT mean lum' $null '1+/-0.10' 'VOID(no metrics)' }
    }
}

Unlock-Gpu
$rows | Format-Table -AutoSize | Out-String -Width 220 | Write-Host
$rows | Export-Csv (Join-Path $Out 'reference.csv') -NoTypeInformation
$rows | ConvertTo-Json -Depth 4 | Set-Content (Join-Path $Out 'reference.json')
$void = @($rows | Where-Object { $_.Status -like 'VOID*' })
if ($void.Count -gt 0) { Write-Host "$($void.Count) case(s) VOID: their numbers are not measurements." -ForegroundColor Red; exit 3 }
exit 0
