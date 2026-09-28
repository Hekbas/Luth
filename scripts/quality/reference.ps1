# Baseline suite: scores the renderer against closed-form values and the unbiased path tracer.
#
# Unlike furnace.ps1 (raster vs path tracer AGREEMENT on env-lit planes), every gate here is either a value
# physics dictates or the --reference path tracer (no firefly clamp, Russian-roulette depth), so an error the
# two paths share can no longer cancel. Most absolute gates are EXPECTED to fail today: the failures are the
# targets the later fidelity work closes, recorded so progress is a number rather than an impression.
#
#   .\reference.ps1                          # everything, results in .\reference
#   .\reference.ps1 -Suites fixtures,display # subset: fixtures | display | signal | contracts | temporal | scenes
#   .\reference.ps1 -TestProject <path>      # project holding the reference scenes (Sponza, Dimitrescu, Bistro)
#
# Fixtures come from make_reference_fixtures.py. Exit 3 from any run means Vulkan validation errors; that
# run's numbers are void and the suite reports it as such.

param(
    [string]   $Project     = "",
    [string]   $TestProject = "",
    [string[]] $Suites      = @('fixtures', 'display', 'signal', 'contracts', 'temporal', 'scenes'),
    [int]      $Spp         = 256,
    [int]      $SceneSpp    = 512,
    [int]      $SceneWidth  = 960,
    [int]      $SceneHeight = 540,
    [string]   $Out         = "reference"
)

$ErrorActionPreference = 'Stop'
$Suites = @($Suites | ForEach-Object { $_ -split ',' })   # -File passes 'a,b' as one string
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$exe  = Join-Path $repo 'bin\windows-x86_64\Debug\LuthShot\LuthShot.exe'
if (-not (Test-Path $exe)) { throw "LuthShot not built: $exe" }
if ([string]::IsNullOrEmpty($Project)) { $Project = Join-Path $repo 'samples\Samples.luthproj' }
if ([string]::IsNullOrEmpty($TestProject)) {
    $TestProject = Join-Path (Split-Path -Parent $repo) 'Luth_PROJECTS\Test_v3.7.3\Test_v3.7.3.luthproj'
}
$sceneDir = Join-Path $repo 'samples\assets\scenes'
$uniformEnv = Join-Path $PSScriptRoot 'fixtures\qa_uniform_env.hdr'
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$rows = New-Object System.Collections.ArrayList

# LuthShot finds the engine root (and so the shaders it compiles) from its working directory: pin it to this
# checkout, or a capture from another worktree's shell silently measures that worktree's shaders.
function Invoke-Shot([string[]] $argv, [string] $log) {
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

# Exit 2 (errors logged, e.g. a scene referencing a missing asset) still measured a valid frame; 1 (capture
# failed) and 3 (validation errors) did not.
function Status-For([int] $exitCode, [bool] $pass) {
    if ($exitCode -eq 3) { return 'VOID(validation)' }
    if ($exitCode -ne 0 -and $exitCode -ne 2) { return "VOID(exit $exitCode)" }
    $s = if ($pass) { 'PASS' } else { 'FAIL' }
    if ($exitCode -eq 2) { $s += '*' }
    return $s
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
        $ref   = "$Out\$name.pt.hdr"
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
        foreach ($mode in 'raster', 'pt') {
            $tag  = "$name.$mode"
            $argv = $base + @('--metrics', "$Out\$tag.json", '--hdr', "$Out\$tag.hdr")
            if ($mode -eq 'pt') { $argv += @('--reference', '--frames', '4', '--spp', "$Spp") }
            else                { $argv += @('--frames', '48') }
            $code = Invoke-Shot $argv "$Out\$tag.log"
            $j = Read-Json "$Out\$tag.json"
            $abs = if ($j) { $j.absolute } else { $null }
            $err = if ($abs) { [math]::Round($abs.meanRelErr, 4) } else { $null }
            $tol = if ($mode -eq 'pt') { 0.02 } else { 0.05 }
            Add-Row 'sealed-box' $tag ("meanRelErr vs {0:N4}" -f $expect) $err "+/-$tol" (Status-For $code ($abs -and [math]::Abs($abs.meanRelErr) -le $tol))
        }
    }

    # Lights-off decay and light-on step in the brightest box: how long history keeps energy that is gone.
    $name = 'qa_box_a80'
    $code = Invoke-Shot @($Project, '--scene', (Join-Path $sceneDir "$name.luth"), '--width', '320', '--height', '240',
                          '--set', 'harness.sky=0', '--frames', '48',
                          '--sequence', "$Out\$name.seq.json", '--seq-frames', '120',
                          '--seq-event', '30:lights-off', '--seq-event', '75:lights-on') "$Out\$name.seq.log"
    $seq = Read-Json "$Out\$name.seq.json"
    if ($seq) {
        $off = $seq.events | Where-Object { $_.kind -eq 'lights-off' }
        $on  = $seq.events | Where-Object { $_.kind -eq 'lights-on' }
        Add-Row 'decay' $name 'frames to <1% after lights-off' $off.framesTo1pctOfStart 'record' (Status-For $code $true) ("settled {0:N4}" -f $off.settled)
        Add-Row 'decay' $name 'frames to 90% after lights-on' $on.framesTo90pct 'record' (Status-For $code $true)
    }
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
    $codes = @{}
    foreach ($bloom in 0, 1) {
        $tag = "display_uniform_bloom$bloom"
        $code = Invoke-Shot @($Project, '--scene', $scene, '--width', '512', '--height', '288', '--frames', '4',
                              '--set', 'harness.inject=1', '--set', 'postProcess.bloomThreshold=0',
                              '--set', "postProcess.bloomIntensity=$(if ($bloom) {0.5} else {0})",
                              '--ldr-metrics', "$Out\$tag.json") "$Out\$tag.log"
        $j = Read-Json "$Out\$tag.json"
        $codes[$bloom] = if ($j) { $j.meanCode[1] } else { $null }
    }
    if ($codes[0] -ne $null -and $codes[1] -ne $null) {
        $d = [math]::Round($codes[1] - $codes[0], 2)
        Add-Row 'display' 'uniform field' 'bloom on - off (codes)' $d '+/-1' (Status-For 0 ([math]::Abs($d) -le 1.0))
    }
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
            $m = (& python (Join-Path $PSScriptRoot 'hdr_stats.py') --compare "$Out\$tag.pfm" $ref) | ConvertFrom-Json
            $v = if ($m) { $m.relMSE } else { $null }
            Add-Row 'signal' "scale $mode $($c.Tag)" 'relMSE vs x1' $v '<= 1e-4' (Status-For ([math]::Max($c0, $code)) ($m -and $v -le 1e-4))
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
}

# ---- Single-path contracts: every path evaluates the same BSDF, lights and visibility ----
if ($Suites -contains 'contracts') {
    $hdrStats = Join-Path $PSScriptRoot 'hdr_stats.py'
    $rois = Get-Content (Join-Path $PSScriptRoot 'fixtures\qa_contract_rois.json') -Raw | ConvertFrom-Json
    function Roi-Lum([string] $file, [string[]] $list) {
        $j = (& python $hdrStats $file @list) | ConvertFrom-Json
        return @($j.rois | ForEach-Object { $_ })
    }

    # Furnace spheres the raster cannot pass by construction (F0 = 0.5 metal, coat, sheen) plus the F0 = 1 ends,
    # scored against the path tracer: disc mean, and ring means so a grazing-angle error cannot hide in the disc.
    $roi = '0.5,0.5,0.415'
    foreach ($name in 'qa_sphere_metal50_r50', 'qa_sphere_coat_r50', 'qa_sphere_sheen_r50', 'qa_sphere_metal_r10', 'qa_sphere_metal_r100') {
        $base = @($Project, '--scene', (Join-Path $sceneDir "$name.luth"), '--width', '320', '--height', '240',
                  '--env', $uniformEnv, '--roi', $roi)
        # --compare reads RGBE; the ring scoring reads the float .pfm twins.
        $ref = "$Out\$name.pt.hdr"; $refF = "$Out\$name.pt.pfm"; $tst = "$Out\$name.raster.pfm"
        $c1 = Invoke-Shot ($base + @('--reference', '--frames', '4', '--spp', "$Spp", '--hdr', $ref)) "$Out\$name.pt.log"
        $c1 = [math]::Max($c1, (Invoke-Shot ($base + @('--reference', '--frames', '4', '--spp', "$Spp", '--hdr', $refF)) "$Out\$name.ptf.log"))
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
    $loop = "$Out\qa_di_lights.loop.hdr"
    $c1 = Invoke-Shot ($diBase + @('--set', 'restirDi.enabled=0', '--frames', '16', '--hdr', $loop)) "$Out\qa_di_lights.loop.log"
    $c2 = Invoke-Shot ($diBase + $raw + @('--frames', '16', '--sequence', "$Out\qa_di_lights.seq.json", '--seq-frames', '64',
                                         '--hdr', "$Out\qa_di_lights.est.pfm", '--compare', $loop, '--metrics', "$Out\qa_di_lights.est.json")) "$Out\qa_di_lights.est.log"
    $c3 = Invoke-Shot ($diBase + @('--frames', '48', '--hdr', "$Out\qa_di_lights.default.pfm", '--compare', $loop,
                                   '--metrics', "$Out\qa_di_lights.default.json")) "$Out\qa_di_lights.default.log"
    $e = Read-Json "$Out\qa_di_lights.est.json"; $d = Read-Json "$Out\qa_di_lights.default.json"
    if ($e) { Add-Row 'contracts' 'DI estimator (time-avg) vs loop' 'meanLumRatio' ([math]::Round($e.meanLumRatio, 4)) '1+/-0.01' (Status-For ([math]::Max($c1, $c2)) ([math]::Abs($e.meanLumRatio - 1) -le 0.01)) ("relMSE {0:N4}" -f $e.relMSE) }
    if ($d) { Add-Row 'contracts' 'DI default pipeline vs loop' 'meanLumRatio' ([math]::Round($d.meanLumRatio, 4)) 'record' (Status-For ([math]::Max($c1, $c3)) $true) ("relMSE {0:N4}" -f $d.relMSE) }

    # Spot shadows on every receiver class: the slab covers the whole cone, so floor, transparent quad and fog below
    # it must go dark; each ROI is divided by the castShadows = false twin (which must itself be lit).
    $spotLum = @{}
    foreach ($v in 'qa_spot_shadow', 'qa_spot_noshadow') {
        $f = "$Out\$v.pfm"
        $c = Invoke-Shot @($Project, '--scene', (Join-Path $sceneDir "$v.luth"), '--width', '320', '--height', '240',
                           '--set', 'renderMode=0', '--set', 'harness.sky=0', '--set', 'volumetric.rtShadows=1',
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
        if (-not $seq) { continue }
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

# ---- Reference scenes ----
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

if ($Suites -contains 'temporal' -and (Test-Path $TestProject)) {
    foreach ($s in $scenes) {
        $tag = "$($s.Name).temporal"
        $code = Invoke-Shot (@($TestProject, '--scene', (Join-Path $testScenes $s.Scene), '--width', "$SceneWidth",
                              '--height', "$SceneHeight", '--frames', '48', '--sequence', "$Out\$tag.json",
                              '--seq-frames', '60') + $sceneCommon + $rasterOnly) "$Out\$tag.log"
        $j = Read-Json "$Out\$tag.json"
        $v = if ($j) { [math]::Round($j.temporalCoV.mean, 4) } else { $null }
        Add-Row 'temporal' $tag 'static per-pixel CoV (mean)' $v 'record' (Status-For $code ($j -ne $null)) ("p95 {0:N4}" -f $j.temporalCoV.p95)
    }
}

if ($Suites -contains 'scenes' -and (Test-Path $TestProject)) {
    foreach ($s in $scenes) {
        $scene = Join-Path $testScenes $s.Scene
        $base  = @($TestProject, '--scene', $scene, '--width', "$SceneWidth", '--height', "$SceneHeight") + $sceneCommon
        $ref   = "$Out\$($s.Name).pt.hdr"
        $c1 = Invoke-Shot ($base + @('--reference', '--frames', '8', '--spp', "$SceneSpp", '--hdr', $ref,
                                     '--shot', "$Out\$($s.Name).pt.png")) "$Out\$($s.Name).pt.log"
        $c2 = Invoke-Shot ($base + $rasterOnly + @('--frames', '64', '--hdr', "$Out\$($s.Name).raster.hdr", '--compare', $ref,
                                     '--metrics', "$Out\$($s.Name).json", '--error-map', "$Out\$($s.Name).err.png",
                                     '--shot', "$Out\$($s.Name).raster.png", '--timing', "$Out\$($s.Name).timing.json")) "$Out\$($s.Name).raster.log"
        $m = Read-Json "$Out\$($s.Name).json"
        $t = Read-Json "$Out\$($s.Name).timing.json"
        $code = [math]::Max($c1, $c2)
        if ($m) {
            Add-Row 'scene' "$($s.Name) ($($s.Kind))" 'raster/PT mean lum' ([math]::Round($m.meanLumRatio, 4)) '1+/-0.10' (Status-For $code ([math]::Abs($m.meanLumRatio - 1) -le 0.10))
            Add-Row 'scene' "$($s.Name) ($($s.Kind))" 'relMSE' ([math]::Round($m.relMSE, 4)) '<=0.05' (Status-For $code ($m.relMSE -le 0.05))
        }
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
        $ref  = "$Out\$tag.pt.hdr"
        $c1 = Invoke-Shot ($base + @('--reference', '--frames', '8', '--spp', "$SceneSpp", '--hdr', $ref)) "$Out\$tag.pt.log"
        $c2 = Invoke-Shot ($base + $rasterOnly + @('--frames', '64', '--hdr', "$Out\$tag.raster.hdr", '--compare', $ref,
                                     '--metrics', "$Out\$tag.json")) "$Out\$tag.raster.log"
        $m = Read-Json "$Out\$tag.json"
        if ($m -and $m.refMeanLum -lt 1e-3 -and $m.testMeanLum -lt 1e-3) {
            # The scene has none of this source: both sides dark, and their ratio is noise over noise.
            Add-Row 'isolation' $tag 'raster/PT mean lum' 'n/a' '1+/-0.10' 'n/a' ("no such source (PT {0:N5}, raster {1:N5})" -f $m.refMeanLum, $m.testMeanLum)
        }
        elseif ($m) {
            Add-Row 'isolation' $tag 'raster/PT mean lum' ([math]::Round($m.meanLumRatio, 4)) '1+/-0.10' (Status-For ([math]::Max($c1, $c2)) ([math]::Abs($m.meanLumRatio - 1) -le 0.10)) ("PT mean {0:N4}" -f $m.refMeanLum)
        }
    }
}

$rows | Format-Table -AutoSize | Out-String -Width 220 | Write-Host
$rows | Export-Csv (Join-Path $Out 'reference.csv') -NoTypeInformation
$rows | ConvertTo-Json -Depth 4 | Set-Content (Join-Path $Out 'reference.json')
$void = @($rows | Where-Object { $_.Status -like 'VOID*' })
if ($void.Count -gt 0) { Write-Host "$($void.Count) case(s) VOID: their numbers are not measurements." -ForegroundColor Red; exit 3 }
exit 0
