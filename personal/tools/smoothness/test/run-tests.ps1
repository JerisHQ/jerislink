<#
.SYNOPSIS
  Self-test of the smoothness tools (Windows PowerShell 5.1). Needs no screen
  and no viewer: everything runs on made-up data.

.DESCRIPTION
  - JlSmooth.cs page frames, PRNG, Gray code and tiles against golden.json
    (the same file the HTML page is checked against)
  - finding and reading the page in synthetic screen pictures (scaled,
    offset, HiDPI, 1:1, brightness shift, noise)
  - percentiles, PSNR-Y and SSIM-Y against hand values and a naive SSIM
  - the analyzer on a made-up run folder (latency, fps, outage, quality)
    through summary.csv and jlsmooth-analyze.ps1 exit codes; an id gap
    with an unread or merged frame in it is uncertain, not dropped; an
    outage set with a failed block, a rule left or a missing outage does
    not count
  - latency trials on a fake screen: no key without a confirmed focus, and
    the flip frame must read with the expected key count
  - the outage script with a fake firewall (call order, cleanup on failure,
    no rules unless the cleanup task is verified; -Cleanup keeps the
    cleanup task while a rule is left; the outage set the runner drives:
    CSV rows, stop on a failed block, a rule left or a stopped probe), the
    write-access check for what the cleanup task runs and, unless
    -NoFirewall, the real Windows Firewall and cleanup task (needs admin)
  - all scripts parse; jlsmooth-run.ps1 has the same parameters as
    jlsmooth.ps1 and registers the probe task with run level Limited; the probe
    never loads the outage script and refuses outage mode without the runner

  Exit code 0 when every check passes, 1 otherwise.
#>
param([switch]$NoFirewall, [string]$Work = '')

$ErrorActionPreference = 'Stop'
$Inv = [System.Globalization.CultureInfo]::InvariantCulture
$Here = Split-Path -Parent $PSScriptRoot
if (-not $Work) { $Work = Join-Path ([System.IO.Path]::GetTempPath()) ('jlsmooth-test-' + [guid]::NewGuid().ToString('N').Substring(0, 8)) }
New-Item -ItemType Directory -Force -Path $Work | Out-Null
Write-Host ('work folder ' + $Work)

$script:Fails = 0
$script:Passes = 0
function Ok([string]$name, [bool]$cond, [string]$detail = '') {
    if ($cond) { $script:Passes++; Write-Host ('ok   ' + $name) }
    else { $script:Fails++; Write-Host ('FAIL ' + $name + '  ' + $detail) }
}
function S([double]$v) { return $v.ToString('R', $Inv) }
function Near([string]$name, [double]$got, [double]$want, [double]$tol) {
    Ok $name ([math]::Abs($got - $want) -le $tol) ('got ' + (S $got) + ' want ' + (S $want) + ' +/- ' + (S $tol))
}
function Eq([string]$name, $got, $want) { Ok $name ([string]$got -eq [string]$want) ('got [' + $got + '] want [' + $want + ']') }
function Section([string]$name, [scriptblock]$body) {
    Write-Host ''
    Write-Host ('== ' + $name)
    try { & $body }
    catch { $script:Fails++; Write-Host ('FAIL ' + $name + ' threw: ' + $_.Exception.Message); Write-Host $_.ScriptStackTrace }
}

Add-Type -AssemblyName System.Drawing
Add-Type -Path (Join-Path $Here 'JlSmooth.cs') -ReferencedAssemblies System.Drawing
$golden = Get-Content -Raw -LiteralPath (Join-Path $Here 'golden.json') | ConvertFrom-Json

function New-Map([int]$w, [int]$h, [int]$dpr4, [double]$sx, [double]$sy, [double]$ox, [double]$oy) {
    $m = New-Object JlSmooth.Map
    $m.W = $w; $m.H = $h; $m.Dpr4 = $dpr4; $m.Sx = $sx; $m.Sy = $sy; $m.Ox = $ox; $m.Oy = $oy
    $m.L = New-Object JlSmooth.Layout -ArgumentList $w, $h, $dpr4
    return $m
}
function Render([int]$mode, [uint32]$id, [int]$w, [int]$h, [int]$dpr4, [int]$patch) {
    return [JlSmooth.Page]::Render([JlSmooth.Page]::Golden($mode, $id, $w, $h, $dpr4, $patch))
}
function Find-Page($img) {
    $log = $null
    $m = [JlSmooth.Locate]::Find($img, [ref]$log)
    return @($m, $log)
}

# ------------------------------------------------------------------ page
Section 'page core vs golden.json' {
    foreach ($c in $golden.cases) {
        $st = [JlSmooth.Page]::Golden([int]$c.mode, [uint32]$c.id, [int]$c.W, [int]$c.H, [int]$c.dpr4, [int]$c.patch)
        $w = [JlSmooth.Page]::Words($st)
        $want = @($c.words | ForEach-Object { [string]$_ }) -join ' '
        Eq ('words ' + $c.name) (@($w | ForEach-Object { [string]$_ }) -join ' ') $want
        Eq ('frame sha256 ' + $c.name) ([JlSmooth.Page]::Render($st).Sha256Rgba()) $c.sha256
    }
    foreach ($p in $golden.prng.PSObject.Properties) {
        $g = New-Object 'JlSmooth.Page+Prng' -ArgumentList ([Convert]::ToUInt32($p.Name.Substring(2), 16))
        $got = @(1..8 | ForEach-Object { [string]$g.Next() }) -join ' '
        Eq ('prng ' + $p.Name) $got ((@($p.Value | ForEach-Object { [string]$_ })) -join ' ')
    }
    foreach ($pair in $golden.gray) {
        Eq ('gray ' + $pair[0]) ([JlSmooth.Page]::Gray([uint32]$pair[0])) $pair[1]
        Eq ('ungray ' + $pair[1]) ([JlSmooth.Page]::Ungray([uint32]$pair[1])) $pair[0]
    }
    Eq 'heavy tile' ([JlSmooth.Page]::HeavyTile.Sha256Rgba()) $golden.tiles.heavy
    Eq 'still tile' ([JlSmooth.Page]::StillTile.Sha256Rgba()) $golden.tiles.still
}

# ---------------------------------------------------------------- locate
Section 'find and read the page in synthetic screens' {
    foreach ($mode in 0..4) {
        $id = [uint32](1234 + $mode)
        $page = Render $mode $id 1600 900 4 0
        $truth = New-Map 1600 900 4 0.6 0.6 37.3 51.7
        $screen = [JlSmooth.Synth]::Place($page, $truth, 1280, 800, 40)
        $f = Find-Page $screen
        $m = $f[0]
        Ok ('found, scaled 0.6, mode ' + $mode) ($m -ne $null) $f[1]
        if ($m -eq $null) { continue }
        Near ('  sx mode ' + $mode) $m.Sx 0.6 0.003
        Near ('  sy mode ' + $mode) $m.Sy 0.6 0.003
        Near ('  ox mode ' + $mode) $m.Ox 37.3 1.0
        Near ('  oy mode ' + $mode) $m.Oy 51.7 1.0
        Eq ('  page size mode ' + $mode) ('{0}x{1} dpr4 {2}' -f $m.W, $m.H, $m.Dpr4) '1600x900 dpr4 4'
        $r = [JlSmooth.Locate]::Read($screen, 0, 0, $m)
        Ok ('  read valid mode ' + $mode) $r.Valid $r.Reason
        Eq ('  id mode ' + $mode) $r.Id16 $id
        Eq ('  mode ' + $mode) $r.Mode $mode
        Eq ('  keys, lag, missed mode ' + $mode) ('{0} {1} {2}' -f $r.Keys, $r.Lag10, $r.Missed) '5 2748 4660'
        if ($mode -eq 2) {
            [JlSmooth.Synth]::AddConst($screen, 6)
            $f2 = Find-Page $screen
            Ok '  found after +6 brightness' ($f2[0] -ne $null) $f2[1]
            if ($f2[0]) { $r2 = [JlSmooth.Locate]::Read($screen, 0, 0, $f2[0]); Ok '  read after +6 brightness' ($r2.Valid -and $r2.Id16 -eq $id) $r2.Reason }
        }
    }

    # Latency patch: white (patch 0) and black (patch 1) read apart.
    $luma = @()
    foreach ($patch in 0, 1) {
        $truth = New-Map 1600 900 4 0.6 0.6 37.3 51.7
        $screen = [JlSmooth.Synth]::Place((Render 0 77 1600 900 4 $patch), $truth, 1280, 800, 40)
        $luma += [JlSmooth.Locate]::Read($screen, 0, 0, $truth).PatchLuma
    }
    Ok ('patch luma white vs black: ' + ($luma -join ' / ')) ($luma[0] -ge 128 -and $luma[1] -lt 128 -and $luma[1] -ge 0)

    # HiDPI: a 4032x2268 device-pixel page (dpr 2) shown on a 1920x1080 screen.
    $page = Render 1 40000 4032 2268 8 0
    $s = 1920.0 / 4032
    $truth = New-Map 4032 2268 8 $s $s 0 0
    $screen = [JlSmooth.Synth]::Place($page, $truth, 1920, 1080, 0)
    $f = Find-Page $screen
    Ok 'found, HiDPI 4032x2268 on 1920x1080' ($f[0] -ne $null) $f[1]
    if ($f[0]) {
        Near '  sx HiDPI' $f[0].Sx $s 0.003
        Eq '  dpr4 HiDPI' $f[0].Dpr4 8
        $r = [JlSmooth.Locate]::Read($screen, 0, 0, $f[0])
        Ok '  read HiDPI' ($r.Valid -and $r.Id16 -eq 40000 -and $r.Mode -eq 1) ('valid ' + $r.Valid + ' id ' + $r.Id16 + ' ' + $r.Reason)
    }

    # 1:1 (local browser at dpr 1).
    $page = Render 4 65537 1024 768 4 0
    $truth = New-Map 1024 768 4 1 1 0 0
    $screen = [JlSmooth.Synth]::Place($page, $truth, 1024, 768, 0)
    $f = Find-Page $screen
    Ok 'found, 1:1 1024x768' ($f[0] -ne $null) $f[1]
    if ($f[0]) {
        Near '  sx 1:1' $f[0].Sx 1 0.002
        $r = [JlSmooth.Locate]::Read($screen, 0, 0, $f[0])
        Ok '  read 1:1 (id wraps to 1)' ($r.Valid -and $r.Id16 -eq 1 -and $r.Mode -eq 4) ('id ' + $r.Id16 + ' ' + $r.Reason)
    }

    # Noise: nothing to find.
    $noise = New-Object JlSmooth.Img -ArgumentList 800, 600
    (New-Object System.Random 7).NextBytes($noise.P)
    $f = Find-Page $noise
    Ok 'noise screen: no page found' ($f[0] -eq $null) $f[1]
}

# ------------------------------------------------------------ statistics
Section 'percentiles, PSNR-Y, SSIM-Y' {
    $a = [double[]](1..100)
    Near 'p50 of 1..100' ([JlSmooth.Stats]::Pct($a, 0.5)) 50.5 1e-9
    Near 'p95 of 1..100' ([JlSmooth.Stats]::Pct($a, 0.95)) 95.05 1e-9
    Near 'p99 of 1..100' ([JlSmooth.Stats]::Pct($a, 0.99)) 99.01 1e-9
    Near 'p5 of 1..100' ([JlSmooth.Stats]::Pct($a, 0.05)) 5.95 1e-9
    Ok 'pct of nothing is NaN' ([double]::IsNaN([JlSmooth.Stats]::Pct([double[]]@(), 0.5)))

    $n = 32 * 32
    $x = New-Object double[] $n; $y = New-Object double[] $n; $z = New-Object double[] $n
    for ($i = 0; $i -lt $n; $i++) {
        $x[$i] = 100; $y[$i] = 110
        $z[$i] = 128 + 4 * $(if ((($i % 32) + [math]::Floor($i / 32)) % 2 -eq 0) { 1 } else { -1 })
    }
    $c1 = (0.01 * 255) * (0.01 * 255)
    Near 'PSNR 100 vs 110 = 10 log10(255^2/100)' ([JlSmooth.Quality]::Psnr($x, $y, $null)) (10 * [math]::Log10(65025 / 100.0)) 1e-9
    Near '  (= 28.1308 dB)' ([JlSmooth.Quality]::Psnr($x, $y, $null)) 28.1308 1e-4
    Near 'SSIM 100 vs 110 = (22000+C1)/(22100+C1)' ([JlSmooth.Quality]::Ssim($x, $y, 32, 32, $null)) ((22000 + $c1) / (22100 + $c1)) 1e-9
    Near 'PSNR identical = 100 (cap)' ([JlSmooth.Quality]::Psnr($x, $x, $null)) 100 0
    Near 'SSIM identical = 1' ([JlSmooth.Quality]::Ssim($x, $x, 32, 32, $null)) 1 1e-12
    $flat = New-Object double[] $n; for ($i = 0; $i -lt $n; $i++) { $flat[$i] = 128 }
    Near 'PSNR +/-4 checker = 10 log10(255^2/16) = 36.0896 dB' ([JlSmooth.Quality]::Psnr($flat, $z, $null)) 36.0896 1e-4

    # Naive SSIM: every 11x11 window weighted directly (no separable filter).
    $w = 24; $h = 20
    $rnd = New-Object System.Random 11
    $ra = New-Object double[] ($w * $h); $rb = New-Object double[] ($w * $h)
    for ($i = 0; $i -lt $ra.Length; $i++) { $ra[$i] = $rnd.Next(256); $rb[$i] = [math]::Min(255, [math]::Max(0, $ra[$i] + $rnd.Next(-30, 31))) }
    $g = New-Object double[] 11; $gs = 0
    for ($i = 0; $i -lt 11; $i++) { $g[$i] = [math]::Exp( - (($i - 5) * ($i - 5)) / (2 * 1.5 * 1.5)); $gs += $g[$i] }
    for ($i = 0; $i -lt 11; $i++) { $g[$i] /= $gs }
    $c2 = (0.03 * 255) * (0.03 * 255)
    $mask = New-Object bool[] ($w * $h)
    $sumAll = 0.0; $cntAll = 0; $sumMask = 0.0; $cntMask = 0
    for ($cy = 5; $cy -lt $h - 5; $cy++) {
        for ($cx = 5; $cx -lt $w - 5; $cx++) {
            $ma = 0.0; $mb = 0.0; $saa = 0.0; $sbb = 0.0; $sab = 0.0
            for ($j = -5; $j -le 5; $j++) {
                for ($i = -5; $i -le 5; $i++) {
                    $wt = $g[$i + 5] * $g[$j + 5]; $p = ($cy + $j) * $w + $cx + $i
                    $ma += $wt * $ra[$p]; $mb += $wt * $rb[$p]
                    $saa += $wt * $ra[$p] * $ra[$p]; $sbb += $wt * $rb[$p] * $rb[$p]; $sab += $wt * $ra[$p] * $rb[$p]
                }
            }
            $v = ((2 * $ma * $mb + $c1) * (2 * ($sab - $ma * $mb) + $c2)) / (($ma * $ma + $mb * $mb + $c1) * (($saa - $ma * $ma) + ($sbb - $mb * $mb) + $c2))
            $sumAll += $v; $cntAll++
            if ($cx -lt 12) { $mask[$cy * $w + $cx] = $true; $sumMask += $v; $cntMask++ }
        }
    }
    Near 'SSIM vs naive reference (random 24x20)' ([JlSmooth.Quality]::Ssim($ra, $rb, $w, $h, $null)) ($sumAll / $cntAll) 1e-9
    Near 'SSIM with a mask vs naive reference' ([JlSmooth.Quality]::Ssim($ra, $rb, $w, $h, $mask)) ($sumMask / $cntMask) 1e-9

    # Compare(): screen against the page drawn again from (mode, id).
    $page = Render 3 5 1024 768 4 0
    $m1 = New-Map 1024 768 4 1 1 0 0
    $sc = [JlSmooth.Quality]::Compare($page, $m1, 3, 5)
    Near 'Compare 1:1 SSIM = 1' $sc.SsimAll 1 1e-9
    Near 'Compare 1:1 PSNR = 100' $sc.PsnrAll 100 0
    Ok 'Compare 1:1 text zone scored' (-not [double]::IsNaN($sc.SsimText)) $sc.Note
    $page = Render 3 5 1600 900 4 0
    $m6 = New-Map 1600 900 4 0.6 0.6 37.3 51.7
    $screen = [JlSmooth.Synth]::Place($page, $m6, 1280, 800, 40)
    $sc = [JlSmooth.Quality]::Compare($screen, $m6, 3, 5)
    Ok ('Compare scaled 0.6: SSIM ' + (S $sc.SsimAll) + ' > 0.99') ($sc.SsimAll -gt 0.99)
    Ok ('Compare scaled 0.6: PSNR ' + (S $sc.PsnrAll) + ' > 40') ($sc.PsnrAll -gt 40)
    $clean = $sc.SsimAll
    [JlSmooth.Synth]::AddConst($screen, 12)
    $sc = [JlSmooth.Quality]::Compare($screen, $m6, 3, 5)
    Ok ('Compare +12 brightness: PSNR ' + (S $sc.PsnrAll) + ' < 32, SSIM lower') ($sc.PsnrAll -lt 32 -and $sc.SsimAll -lt $clean)

    $png = Join-Path $Work 'roundtrip.png'
    [JlSmooth.Png]::Save($screen, $png)
    $back = [JlSmooth.Png]::Load($png)
    Eq 'PNG round trip size' ('{0}x{1}' -f $back.W, $back.H) '1280x800'
    Near 'PNG round trip luma identical' ([JlSmooth.Quality]::Psnr([JlSmooth.Quality]::LumaPlane($screen), [JlSmooth.Quality]::LumaPlane($back), $null)) 100 0
}

Section 'ids and maps' {
    Eq 'IdDelta 65534 -> 2' ([JlSmooth.Analyzer]::IdDelta(2, 65534)) 4
    Eq 'IdDelta 2 -> 65534' ([JlSmooth.Analyzer]::IdDelta(65534, 2)) -4
    Eq 'IdDelta same' ([JlSmooth.Analyzer]::IdDelta(9, 9)) 0
    $m = New-Map 1600 900 4 0.123456789 0.6 -3.25 51.7
    $kv = New-Object 'System.Collections.Generic.Dictionary[string,string]'
    foreach ($l in $m.Save().Split("`n")) { $i = $l.IndexOf('='); if ($i -gt 0) { $kv[$l.Substring(0, $i)] = $l.Substring($i + 1) } }
    $b = [JlSmooth.Map]::Load($kv)
    Eq 'Map save/load' $b.ToString() $m.ToString()
    Ok 'Map save/load exact doubles' ($b.Sx -eq $m.Sx -and $b.Ox -eq $m.Ox)
}

# -------------------------------------------------------------- analyzer
function New-Rec([long]$qpc, [uint32]$accum, [int]$id, [int]$mode, [bool]$valid) {
    $r = New-Object JlSmooth.FrameRec
    $r.Qpc = $qpc; $r.Accum = $accum
    $r.R = New-Object JlSmooth.FrameRead
    $r.R.Valid = $valid
    if ($valid) { $r.R.Id16 = [uint32]$id; $r.R.Mode = $mode; $r.R.Missed = 7; $r.R.Keys = 3; $r.R.PatchLuma = 250 }
    return $r
}
function Write-Lines([string]$path, [string[]]$lines) { [System.IO.File]::WriteAllText($path, ($lines -join "`n") + "`n") }

Section 'fps check limit for merged frames' {
    # 60 frames at 30 Hz, each merging two page frames (a screen without a
    # GPU does this): 59 ids skipped, none provably dropped.
    $recs = New-Object 'System.Collections.Generic.List[JlSmooth.FrameRec]'
    for ($k = 0; $k -lt 60; $k++) { $recs.Add((New-Rec (10000000 + $k * 333333) 2 (2 * $k) 1 $true)) }
    $fs = [JlSmooth.Analyzer]::Frames($recs)
    $a = [JlSmooth.Analyzer]::Fps($fs, 10000000, 1)
    Ok 'default limit: invalid' (-not $a.Ok) $a.Why
    Eq 'default limit: reason' $a.Why 'probe uncertain 100.00% > 1.00%'
    $b = [JlSmooth.Analyzer]::Fps($fs, 10000000, 1, 100)
    Ok 'limit 100%: valid' $b.Ok $b.Why
    Eq 'merged ids are not drops' $b.Dropped 0
    Eq 'merged ids counted as uncertain' $b.UncertainIds 59
}

Section 'an id gap with an unread frame in it is uncertain' {
    # 100, an unreadable frame, 102 (AccumulatedFrames 1 each): the unread
    # frame may have shown 101, so 101 is not a proven drop. 103 -> 105
    # with nothing unread between is one.
    $recs = New-Object 'System.Collections.Generic.List[JlSmooth.FrameRec]'
    $recs.Add((New-Rec 10000000 1 100 1 $true))
    $recs.Add((New-Rec 10166667 1 0 0 $false))
    $recs.Add((New-Rec 10333333 1 102 1 $true))
    $recs.Add((New-Rec 10500000 1 103 1 $true))
    $recs.Add((New-Rec 10833333 1 105 1 $true))
    $a = [JlSmooth.Analyzer]::Fps([JlSmooth.Analyzer]::Frames($recs), 10000000, 1, 100)
    Eq 'dropped: only the gap read on both sides' $a.Dropped 1
    Eq 'uncertain: the gap with the unread frame' $a.UncertainIds 1
    Eq 'garbled' $a.Garbled 1
}

Section 'an id gap with a merged frame in it is uncertain' {
    # A frame between two new ids that merged presents (AccumulatedFrames
    # > 1) may have hidden the skipped ids, even when it reads as a repeat,
    # an older id or another page mode; the next new frame alone (merging
    # nothing) does not make the gap a proven drop.
    function Fps-Of($rows) {
        $recs = New-Object 'System.Collections.Generic.List[JlSmooth.FrameRec]'
        $q = 10000000
        foreach ($x in $rows) { $recs.Add((New-Rec $q $x[1] $x[0] $x[2] $true)); $q += 166667 }
        return [JlSmooth.Analyzer]::Fps([JlSmooth.Analyzer]::Frames($recs), 10000000, 1, 100)
    }
    # 100, 100 again merging 2, 102, 103, 105: 100 -> 102 uncertain,
    # 103 -> 105 dropped (the merge before 102 does not carry over).
    $a = Fps-Of @(@(100, 1, 1), @(100, 2, 1), @(102, 1, 1), @(103, 1, 1), @(105, 1, 1))
    Eq 'merged repeat: dropped' $a.Dropped 1
    Eq 'merged repeat: uncertain' $a.UncertainIds 1
    Eq 'merged repeat: repeats' $a.Repeats 1
    $a = Fps-Of @(@(100, 1, 1), @(99, 2, 1), @(102, 1, 1))
    Eq 'merged reorder: dropped' $a.Dropped 0
    Eq 'merged reorder: uncertain' $a.UncertainIds 1
    Eq 'merged reorder: reorders' $a.Reorders 1
    $a = Fps-Of @(@(100, 1, 1), @(50, 2, 2), @(102, 1, 1))
    Eq 'merged frame in another mode: dropped' $a.Dropped 0
    Eq 'merged frame in another mode: uncertain' $a.UncertainIds 1
    # A repeat that merged nothing changes nothing: 101 is dropped.
    $a = Fps-Of @(@(100, 1, 1), @(100, 1, 1), @(102, 1, 1))
    Eq 'unmerged repeat: dropped' $a.Dropped 1
    Eq 'unmerged repeat: uncertain' $a.UncertainIds 0
}

function Make-Run([string]$dir, [bool]$withInvalid) {
    New-Item -ItemType Directory -Force -Path (Join-Path $dir 'png') | Out-Null
    $hdr = [JlSmooth.Probe]::LatencyHeader
    # A1: loops 1..100 ms + 3 lost trials (2.9% invalid: the set counts).
    $l = @($hdr)
    for ($i = 1; $i -le 100; $i++) { $l += ('{0},500,1000,2000,{1}.000,1,,7,1,black,1,2,ok' -f $i, $i) }
    for ($i = 1; $i -le 3; $i++) { $l += ('{0},500,1000,0,,0,no flip within 1000 ms,-1,-1,,1,-1,ok' -f (100 + $i)) }
    Write-Lines (Join-Path $dir 'A1-latency.csv') $l
    Write-Lines (Join-Path $dir 'A1-latency.meta.txt') @('app=jerislink', 'page_lag_ms=2.0', 'qpc_freq=10000000')
    # calib: the local loop (1..20 ms). No g2g estimate, never pooled.
    $l = @($hdr)
    for ($i = 1; $i -le 20; $i++) { $l += ('{0},500,1000,2000,{1}.000,1,,7,1,black,1,2,ok' -f $i, $i) }
    Write-Lines (Join-Path $dir 'calib-latency.csv') $l
    Write-Lines (Join-Path $dir 'calib-latency.meta.txt') @('app=local', 'page_lag_ms=2.0', 'qpc_freq=10000000')
    if ($withInvalid) {
        # B1: loops 31..120 + 10 lost (10% invalid: the set does not count).
        $l = @($hdr)
        for ($i = 1; $i -le 90; $i++) { $l += ('{0},500,1000,2000,{1}.000,1,,7,1,black,1,2,refocused' -f $i, (30 + $i)) }
        for ($i = 1; $i -le 10; $i++) { $l += ('{0},500,1000,0,,0,no flip within 1000 ms,-1,-1,,1,-1,lost' -f (90 + $i)) }
        Write-Lines (Join-Path $dir 'B1-latency.csv') $l
        Write-Lines (Join-Path $dir 'B1-latency.meta.txt') @('app=parsec', 'page_lag_ms=2.0', 'qpc_freq=10000000')
    }

    # A1 fps heavy: 600 new frames at 60 Hz; one dropped id, one jump of 3
    # with AccumulatedFrames 2 (uncertain), one repeat, one 150 ms freeze
    # that skips 8 ids, one garbled frame. Ids start near 65535 (wrap).
    $dt = 166667
    $recs = New-Object 'System.Collections.Generic.List[JlSmooth.FrameRec]'
    $t = [long]10000000; $idx = 0
    for ($k = 0; $k -lt 600; $k++) {
        $acc = 1
        if ($k -gt 0) {
            $step = 1; $d = $dt
            if ($k -eq 100) { $step = 2 }
            if ($k -eq 200) { $step = 3; $acc = 2 }
            if ($k -eq 400) { $d = 1500000; $step = 9 }
            $t += $d; $idx += $step
        }
        $recs.Add((New-Rec $t $acc ((65530 + $idx) -band 0xFFFF) 1 $true))
        if ($k -eq 300) { $recs.Add((New-Rec ($t + 50000) 1 ((65530 + $idx) -band 0xFFFF) 1 $true)) }
        if ($k -eq 500) { $recs.Add((New-Rec ($t + 50000) 1 0 0 $false)) }
    }
    [JlSmooth.Probe]::WriteFrames((Join-Path $dir 'A1-fps-heavy.csv'), $recs)
    Write-Lines (Join-Path $dir 'A1-fps-heavy.meta.txt') @('app=jerislink', 'mode=1', 'qpc_freq=10000000')

    # Outage: 6 s steady, 1 s block, back at +100 ms on the live id (jump);
    # 20 s steady, 3 s block, back at +200 ms on the old id + 1, then 2 ids
    # per frame until live, then steady. Two garbled frames after the 2nd.
    $recs = New-Object 'System.Collections.Generic.List[JlSmooth.FrameRec]'
    $base = 64000
    for ($k = 0; $k -lt 360; $k++) { $recs.Add((New-Rec (10000000 + $k * $dt) 1 (($base + $k) -band 0xFFFF) 1 $true)) }
    $tb1 = [long](10000000 + 359 * $dt); $tu1 = $tb1 + 10000000
    $t2 = $tu1 + 1000000; $i2 = 359 + [math]::Round(($t2 - $tb1) / $dt)
    for ($k = 0; $k -lt 1200; $k++) { $recs.Add((New-Rec ($t2 + $k * $dt) 1 (($base + $i2 + $k) -band 0xFFFF) 1 $true)) }
    $tb2 = [long]($t2 + 1199 * $dt); $tu2 = $tb2 + 30000000; $ib2 = $i2 + 1199
    $t3 = $tu2 + 2000000; $i3 = $ib2 + 1
    for ($k = 0; $k -lt 900; $k++) {
        $q = [long]($t3 + $k * $dt)
        $recs.Add((New-Rec $q 1 (($base + $i3) -band 0xFFFF) 1 $true))
        if ($k -eq 10 -or $k -eq 20) { $recs.Add((New-Rec ($q + 1000) 1 0 0 $false)) }
        $live = $ib2 + ($q - $tb2) / $dt
        if ($live - $i3 -gt 0) { $i3 += 2 } else { $i3 += 1 }
    }
    [JlSmooth.Probe]::WriteFrames((Join-Path $dir 'A-outage-frames.csv'), $recs)
    # With $withInvalid a third outage whose block failed (the set does not count).
    $ol = @([JlSmooth.Analyzer]::OutageHeader, ('1,1.0,{0},{1},2,0,' -f $tb1, $tu1), ('2,3.0,{0},{1},2,0,' -f $tb2, $tu2))
    $od = '1,3'
    if ($withInvalid) { $ol += '3,1.0,0,90000000000,1,0,add failed: test'; $od = '1,3,1' }
    Write-Lines (Join-Path $dir 'A-outage.csv') $ol
    Write-Lines (Join-Path $dir 'A-outage.meta.txt') @('app=jerislink', 'qpc_freq=10000000', ('durations=' + $od))

    # Quality: 10 shots of a still page shown at 0.6; NIC 25 MB in 10 s.
    $m6 = New-Map 1600 900 4 0.6 0.6 37.3 51.7
    $screen = [JlSmooth.Synth]::Place((Render 3 5 1600 900 4 0), $m6, 1280, 800, 40)
    [JlSmooth.Png]::Save($screen, (Join-Path $dir 'png\A1-still-001.png'))
    $l = @('shot,qpc,id16,mode,valid,png')
    for ($i = 1; $i -le 10; $i++) { $l += ('{0},{1},5,3,1,png\A1-still-001.png' -f $i, (10000000 + $i * 10000000)) }
    Write-Lines (Join-Path $dir 'A1-quality-still.csv') $l
    Write-Lines (Join-Path $dir 'A1-quality-still-nic.csv') @('qpc,rx_bytes', '10000000,0', '110000000,25000000')
    $meta = @('app=jerislink', 'mode=3', 'qpc_freq=10000000', 'nic_rx_start=0', 'nic_rx_end=25000000', 'qpc_start=10000000', 'qpc_end=110000000')
    foreach ($ml in $m6.Save().Split("`n")) { if ($ml) { $meta += 'map.' + $ml } }
    Write-Lines (Join-Path $dir 'A1-quality-still.meta.txt') $meta
}

Section 'analyzer on a made-up run' {
    $dir = Join-Path $Work 'run-synthetic'
    Make-Run $dir $true
    $out = Join-Path $dir 'analysis'
    $invalid = $null
    $md = [JlSmooth.Analyzer]::Run($dir, $out, 10, 12, [ref]$invalid)
    Ok 'summary.md written' (Test-Path -LiteralPath (Join-Path $out 'summary.md'))
    Eq 'invalid sets' ($invalid -join ' | ') 'latency B1: invalid 10.0% > 5% | outage A: outage 3: no block, 1 of 2 rules added (add failed: test)'
    $v = @{}
    foreach ($r in [JlSmooth.Csv]::Read((Join-Path $out 'summary.csv'))) { $v[$r['kind'] + '|' + $r['set'] + '|' + $r['app'] + '|' + $r['content'] + '|' + $r['metric']] = $r['value'] }
    $want = [ordered]@{
        'latency|A1|jerislink|latency|trials'               = '103'
        'latency|A1|jerislink|latency|valid'                = '100'
        'latency|A1|jerislink|latency|invalid_pct'          = '2.91'
        'latency|A1|jerislink|latency|loop_p50_ms'          = '50.50'
        'latency|A1|jerislink|latency|loop_p95_ms'          = '95.05'
        'latency|A1|jerislink|latency|loop_p99_ms'          = '99.01'
        'latency|A1|jerislink|latency|loop_mean_ms'         = '50.50'
        'latency|A1|jerislink|latency|g2g_est_p50_ms'       = '26.80'
        'latency|A1|jerislink|latency|g2g_est_p95_ms'       = '71.35'
        'latency|A1|jerislink|latency|valid_set'            = '1'
        'latency|B1|parsec|latency|invalid_pct'             = '10.00'
        'latency|B1|parsec|latency|loop_p50_ms'             = '75.50'
        'latency|B1|parsec|latency|g2g_est_p50_ms'          = '50.80'
        'latency|B1|parsec|latency|valid_set'               = '0'
        'latency|pooled|jerislink|latency|trials'           = '103'
        'latency|calib|local|latency|loop_p50_ms'          = '10.50'
        'latency|calib|local|latency|valid_set'            = '1'
        'latency_reason|A1|jerislink|latency|no flip within 1000 ms' = '3'
        'fps|A1|jerislink|heavy|frames'                     = '602'
        'fps|A1|jerislink|heavy|new_ids'                    = '600'
        'fps|A1|jerislink|heavy|seconds'                    = '10.12'
        'fps|A1|jerislink|heavy|host_id_rate'               = '60.30'
        'fps|A1|jerislink|heavy|fps_p50'                    = '60.00'
        'fps|A1|jerislink|heavy|fps_p5'                     = '55.60'
        'fps|A1|jerislink|heavy|interval_p50_ms'            = '16.67'
        'fps|A1|jerislink|heavy|interval_p99_ms'            = '16.67'
        'fps|A1|jerislink|heavy|stutters'                   = '1'
        'fps|A1|jerislink|heavy|freezes'                    = '1'
        'fps|A1|jerislink|heavy|freeze_max_ms'              = '150.0'
        'fps|A1|jerislink|heavy|dropped_ids'                = '9'
        'fps|A1|jerislink|heavy|drop_pct'                   = '1.473'
        'fps|A1|jerislink|heavy|uncertain_ids'              = '2'
        'fps|A1|jerislink|heavy|uncertain_frames_pct'       = '0.166'
        'fps|A1|jerislink|heavy|repeats'                    = '1'
        'fps|A1|jerislink|heavy|garbled'                    = '1'
        'fps|A1|jerislink|heavy|host_missed_vsyncs'         = '0'
        'fps|A1|jerislink|heavy|valid_set'                  = '1'
        'fps|pooled|jerislink|heavy|new_ids'                = '600'
        'outage|A|jerislink|1.0|events'                     = '1'
        'outage|A|jerislink|1.0|blocked_events'             = '1'
        'outage|A|jerislink|1.0|first_frame_p50_ms'         = '100.0'
        'outage|A|jerislink|1.0|stable_p50_ms'              = '100.0'
        'outage|A|jerislink|1.0|catch_up_p50_ms'            = '100.0'
        'outage|A|jerislink|3.0|first_frame_p50_ms'         = '200.0'
        'outage|A|jerislink|3.0|stable_p50_ms'              = '200.0'
        'outage|A|jerislink|3.0|catch_up_p50_ms'            = '3333.3'
        'outage|A|jerislink|3.0|sessions_dropped'           = '0'
        'outage|A|jerislink|3.0|not_caught_up'              = '0'
        'outage_event|A#1|jerislink|1.0|freeze_ms'          = '1000.0'
        'outage_event|A#1|jerislink|1.0|garbled'            = '0'
        'outage_event|A#2|jerislink|3.0|freeze_ms'          = '3000.0'
        'outage_event|A#2|jerislink|3.0|garbled'            = '2'
        'outage_event|A#2|jerislink|3.0|blocked'            = '1'
        'quality|A1|jerislink|still|shots'                  = '10'
        'quality|A1|jerislink|still|scored'                 = '10'
        'quality|A1|jerislink|still|nic_mbps'               = '20.000'
        'quality|A1|jerislink|still|valid_set'              = '1'
    }
    foreach ($k in $want.Keys) { Eq $k $v[$k] $want[$k] }
    Ok 'no event for the row where the block failed' (-not $v.ContainsKey('outage_event|A#3|jerislink|1.0|freeze_ms'))
    Ok 'no g2g estimate for the local calib run' ([string]::IsNullOrEmpty($v['latency|calib|local|latency|g2g_est_p50_ms']))
    Ok 'calib is not pooled' (-not $v.ContainsKey('latency|pooled|local|latency|trials'))
    Ok 'no pooled latency for the invalid Parsec set' (-not $v.ContainsKey('latency|pooled|parsec|latency|trials'))
    Ok 'the -nic.csv file is not read as a quality set' (-not $v.ContainsKey('quality|A1|jerislink|still-nic|shots'))
    $ssim = [double]::Parse($v['quality|A1|jerislink|still|ssim_p50'], $Inv)
    Ok ('quality SSIM p50 ' + (S $ssim) + ' > 0.99') ($ssim -gt 0.99)
    $text = [double]::Parse($v['quality|A1|jerislink|still|text_ssim_p50'], $Inv)
    Ok ('quality text SSIM p50 ' + (S $text) + ' > 0.98') ($text -gt 0.98)
    $scores = @(Get-Content -LiteralPath (Join-Path $out 'quality-scores.csv'))
    Eq 'quality-scores.csv rows' ($scores.Count - 1) 10

    # The script, as the operator runs it: exit 1 with an invalid set, 0 without.
    $ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    $o = & $ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Here 'jlsmooth-analyze.ps1') -Dir $dir -RttJerislink 10 -RttParsec 12 -Out (Join-Path $Work 'analysis-cli')
    Eq 'jlsmooth-analyze.ps1 exit with an invalid set' $LASTEXITCODE 1
    Ok 'jlsmooth-analyze.ps1 printed the summary' ((@($o) -join "`n") -match 'Invalid sets')
    $dir2 = Join-Path $Work 'run-synthetic-valid'
    Make-Run $dir2 $false
    & $ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Here 'jlsmooth-analyze.ps1') -Dir $dir2 | Out-Null
    Eq 'jlsmooth-analyze.ps1 exit when all sets are valid' $LASTEXITCODE 0
}

Section 'outage set: failed blocks, rules left and the planned count' {
    $src = Join-Path $Work 'run-synthetic-valid'
    if (-not (Test-Path -LiteralPath (Join-Path $src 'A-outage-frames.csv'))) { Make-Run $src $false }
    $rows = @(Get-Content -LiteralPath (Join-Path $src 'A-outage.csv'))
    $h = $rows[0]; $r1 = $rows[1]; $r2 = $rows[2]
    $f = $r2.Split(','); $f[5] = '1'; $f[6] = 'rules left: JLSMOOTH-jerislink-in'; $r2left = $f -join ','
    function Outage-Case([string]$name, [string[]]$lines, [string]$durations) {
        $d = Join-Path $Work ('outage-' + $name)
        New-Item -ItemType Directory -Force -Path $d | Out-Null
        Copy-Item -LiteralPath (Join-Path $src 'A-outage-frames.csv') -Destination $d -Force
        Write-Lines (Join-Path $d 'A-outage.csv') $lines
        $meta = @('app=jerislink', 'qpc_freq=10000000')
        if ($durations) { $meta += 'durations=' + $durations }
        Write-Lines (Join-Path $d 'A-outage.meta.txt') $meta
        $inv = $null
        [void][JlSmooth.Analyzer]::Run($d, (Join-Path $d 'analysis'), 10, 12, [ref]$inv)
        return (@($inv | Where-Object { $_ -like 'outage A*' }) -join ' | ')
    }
    Eq 'all planned outages done, no rule left: valid' (Outage-Case 'ok' @($h, $r1, $r2) '1,3') ''
    $v = Outage-Case 'left' @($h, $r1, $r2left) '1,3'
    Ok ('a rule left: invalid [' + $v + ']') ($v -like 'outage A: outage 2: 1 rules left*')
    $v = Outage-Case 'failed' @($h, $r1, $r2, '3,1.0,0,90000000000,1,0,add failed: test') '1,3,1'
    Ok ('a failed block: invalid [' + $v + ']') ($v -like 'outage A: outage 3: no block*')
    $v = Outage-Case 'short' @($h, $r1, $r2) '1,3,3'
    Ok ('fewer outages than planned: invalid [' + $v + ']') ($v -like 'outage A: 2 outages in the file, 3 planned*')
    $v = Outage-Case 'noplan' @($h, $r1, $r2) ''
    Ok ('no planned durations: invalid [' + $v + ']') ($v -like 'outage A: no planned durations*')
    $v = Outage-Case 'seconds' @($h, $r1, $r2) '3,3'
    Ok ('an outage of another length than planned: invalid [' + $v + ']') ($v -like 'outage A: outage 1: 1.0 s, planned 3.0 s*')
}

# A probe with no screen: frames, focus and keys come from script blocks.
# Before a J press the patch is white with key count 3; after it the flip
# frame is what $st.Flip says. Digit presses switch the page mode.
function New-FakeProbe($st) {
    $p = New-Object JlSmooth.Probe
    $p.Target = [IntPtr]1
    $p.Source = [Func[int, JlSmooth.FrameRec]] {
        param([int]$ms)
        Start-Sleep -Milliseconds 3
        $r = New-Object JlSmooth.FrameRec
        $r.Qpc = [System.Diagnostics.Stopwatch]::GetTimestamp(); $r.Accum = 1
        $r.R = New-Object JlSmooth.FrameRead
        $st.Id = ($st.Id + 1) -band 0xFFFF
        $r.R.Valid = $true; $r.R.Id16 = [uint32]$st.Id; $r.R.Mode = $st.Mode; $r.R.PatchLuma = 250; $r.R.Keys = 3
        if ($st.Taps -gt 0) {
            $r.R.PatchLuma = 10
            switch ($st.Flip) {
                'ok' { $r.R.Keys = 4 }
                'unreadable' { $r.R.Valid = $false; $r.R.Keys = 0 }
                'keys' { $r.R.Keys = 6 }
            }
        }
        return $r
    }.GetNewClosure()
    $p.IsForeground = [Func[IntPtr, bool]] { param($h) return [bool]$st.Fg }.GetNewClosure()
    $p.Focus = [Func[IntPtr, bool]] { param($h) $st.Focuses++; if ($st.FocusOk) { $st.Fg = $true }; return [bool]$st.FocusOk }.GetNewClosure()
    $p.Tap = [Func[uint16, int, long]] { param($s, $hold) $st.Taps++; return [System.Diagnostics.Stopwatch]::GetTimestamp() }.GetNewClosure()
    $p.TapNow = [Action[uint16, int]] { param($s, $hold) $st.Digits++; $st.Mode = $(if ($s -eq 0x0B) { 0 } else { [int]$s - 1 }) }.GetNewClosure()
    return $p
}
function Fake-Trial($st) {
    $p = New-FakeProbe $st
    $row = $p.Trial(1, (New-Object System.Random 7), 30, 300)
    return $row.Split(',')
}

Section 'latency trial: focus before the key, a readable flip frame' {
    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'ok' }
    $f = Fake-Trial $st
    Eq 'focused, flip reads with key count +1: valid' ($f[5] + ' ' + $f[6] + ' ' + $f[12]) '1  ok'
    Eq 'one key sent' $st.Taps 1

    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $false; FocusOk = $false; Flip = 'ok' }
    $f = Fake-Trial $st
    Eq 'focus lost: no key sent' $st.Taps 0
    Eq 'focus lost: invalid trial' ($f[5] + ' ' + $f[6] + ' ' + $f[12]) '0 focus lost; no key sent lost'

    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $false; FocusOk = $true; Flip = 'ok' }
    $f = Fake-Trial $st
    Eq 'refocused: valid' ($f[5] + ' ' + $f[12]) '1 refocused'
    Eq 'refocused: one key sent' $st.Taps 1

    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'unreadable' }
    $f = Fake-Trial $st
    Eq 'flip frame with an unreadable barcode: invalid' ($f[5] + ' ' + $f[6]) '0 barcode unreadable on the flip frame'

    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'keys' }
    $f = Fake-Trial $st
    Eq 'flip frame with another key count: invalid' ($f[5] + ' ' + $f[6]) '0 key count 3->6'

    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'ok' }
    $p = New-FakeProbe $st
    $p.Target = [IntPtr]::Zero
    $f = $p.Trial(1, (New-Object System.Random 7), 30, 300).Split(',')
    Eq 'no target window: no key sent' $st.Taps 0
    Eq 'no target window: invalid trial' ($f[5] + ' ' + $f[6]) '0 no target window'
}

Section 'page mode switch: no key without focus' {
    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'ok' }
    $p = New-FakeProbe $st
    Eq 'focused: switches to mode 2' $p.SetMode(2, 1000) $true
    Eq 'focused: one digit sent' $st.Digits 1

    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $false; FocusOk = $false; Flip = 'ok' }
    $p = New-FakeProbe $st
    Eq 'focus lost: no switch' $p.SetMode(2, 1000) $false
    Eq 'focus lost: no digit sent' $st.Digits 0
}

# ---------------------------------------------------------------- outage
$OutageScript = Join-Path $Here 'jlsmooth-outage.ps1'
$OutageMod = New-Module -Name jlsmooth-outage-test -ScriptBlock { param($p) . $p } -ArgumentList $OutageScript

Section 'outage script with a fake firewall' {
    $calls = New-Object 'System.Collections.Generic.List[string]'
    $present = New-Object 'System.Collections.Generic.List[string]'
    $cfg = @{ FailOut = $false; KeepIn = $false; DeadMan = 'ok' }
    $fake = @{}
    $fake.AddRule = { param($Name, $Program, $Direction) $calls.Add('add ' + $Name + ' ' + $Direction); if ($cfg.FailOut -and $Direction -eq 'Outbound') { throw 'fake add failure' }; $present.Add($Name) }.GetNewClosure()
    $fake.RemoveRule = { param($Name) $calls.Add('remove ' + $Name); if (-not ($cfg.KeepIn -and $Name -like '*-in')) { [void]$present.Remove($Name) } }.GetNewClosure()
    $fake.ListRules = { $calls.Add('list'); foreach ($n in $present) { $n } }.GetNewClosure()
    $fake.DeadMan = { param($s) $calls.Add('deadman ' + $s); if ($cfg.DeadMan -eq 'throw') { throw 'fake register failure' }; $cfg.DeadMan }.GetNewClosure()

    $r = & $OutageMod { param($b) Invoke-JlsOutage -Backend $b -App 'jerislink' -Program 'C:\x\viewer.exe' -Seconds 0.1 } $fake
    Eq 'call order' ($calls -join ' | ') 'deadman 60 | add JLSMOOTH-jerislink-in Inbound | add JLSMOOTH-jerislink-out Outbound | remove JLSMOOTH-jerislink-out | remove JLSMOOTH-jerislink-in | list'
    Ok 'block time set' ($r.TBlock -gt 0 -and $r.TUnblock -gt $r.TBlock)
    Near 'blocked for about 0.1 s' (($r.TUnblock - $r.TBlock) / [System.Diagnostics.Stopwatch]::Frequency) 0.1 0.08
    Eq 'rules added / left' ('{0}/{1}' -f $r.RulesAdded, $r.RulesLeft) '2/0'
    Eq 'no note' $r.Note ''

    $calls.Clear(); $present.Clear(); $cfg.FailOut = $true
    $r = & $OutageMod { param($b) Invoke-JlsOutage -Backend $b -App 'parsec' -Program 'C:\x\p.exe' -Seconds 0.1 } $fake
    Eq 'failed add: both rules still removed' ($calls -join ' | ') 'deadman 60 | add JLSMOOTH-parsec-in Inbound | add JLSMOOTH-parsec-out Outbound | remove JLSMOOTH-parsec-out | remove JLSMOOTH-parsec-in | list'
    Eq 'failed add: no block time' $r.TBlock 0
    Eq 'failed add: rules added / left' ('{0}/{1}' -f $r.RulesAdded, $r.RulesLeft) '1/0'
    Ok 'failed add: noted' ($r.Note -like 'add failed: fake add failure*') $r.Note

    $calls.Clear(); $present.Clear(); $cfg.FailOut = $false; $cfg.KeepIn = $true
    $r = & $OutageMod { param($b) Invoke-JlsOutage -Backend $b -App 'a' -Program 'C:\x\a.exe' -Seconds 0.05 } $fake
    Eq 'rule left behind is reported' $r.RulesLeft 1
    Ok 'rule left behind is noted, no commas' ($r.Note -eq 'rules left: JLSMOOTH-a-in') $r.Note

    # No rules unless the cleanup task was registered and read back as
    # expected: a dead-man that reports a problem, throws or says nothing.
    foreach ($dm in @('not registered', 'throw', $null)) {
        $calls.Clear(); $present.Clear(); $cfg.KeepIn = $false; $cfg.DeadMan = $dm
        $r = & $OutageMod { param($b) Invoke-JlsOutage -Backend $b -App 'b' -Program 'C:\x\b.exe' -Seconds 0.05 } $fake
        $label = 'cleanup task not verified (' + $(if ($dm) { $dm } else { 'no answer' }) + ')'
        Eq ($label + ': no rule added') ($calls -join ' | ') 'deadman 60 | list'
        Eq ($label + ': no block') ('{0} {1}/{2}' -f $r.TBlock, $r.RulesAdded, $r.RulesLeft) '0 0/0'
        Ok ($label + ': noted') ($r.Note -like 'cleanup task not verified; no rules added*') $r.Note
    }
    $cfg.DeadMan = 'ok'
}

Section 'outage -Cleanup with a fake firewall' {
    $calls = New-Object 'System.Collections.Generic.List[string]'
    $present = New-Object 'System.Collections.Generic.List[string]'
    $cfg = @{ Keep = ''; Throw = '' }
    $fake = @{}
    $fake.AddRule = { throw 'not used' }
    $fake.RemoveRule = { param($Name) $calls.Add('remove ' + $Name); if ($Name -eq $cfg.Throw) { throw 'fake remove failure' }; if ($Name -ne $cfg.Keep) { [void]$present.Remove($Name) } }.GetNewClosure()
    $fake.ListRules = { $calls.Add('list'); foreach ($n in $present) { $n } }.GetNewClosure()
    $fake.DeadMan = { param($s) $calls.Add('deadman ' + $s); 'ok' }.GetNewClosure()
    $fake.UnregisterDeadMan = { $calls.Add('unregister') }.GetNewClosure()
    $two = [string[]]@('JLSMOOTH-a-in', 'JLSMOOTH-a-out')

    # Every rule removed: the cleanup task is no longer needed.
    $present.AddRange($two)
    $c = & $OutageMod { param($b) Invoke-JlsCleanup -Backend $b } $fake
    Eq 'all removed: calls' ($calls -join ' | ') 'list | remove JLSMOOTH-a-in | remove JLSMOOTH-a-out | list | unregister'
    Eq 'all removed: rules left, task removed' ('{0} {1}' -f $c.RulesLeft, $c.TaskRemoved) '0 True'

    # A rule stays: the cleanup task is kept and set to run again, so
    # SYSTEM removes the rule even if nobody looks again.
    $calls.Clear(); $present.Clear(); $present.AddRange($two); $cfg.Keep = 'JLSMOOTH-a-in'
    $c = & $OutageMod { param($b) Invoke-JlsCleanup -Backend $b } $fake
    Ok 'rule left: cleanup task not removed' (-not $calls.Contains('unregister')) ($calls -join ' | ')
    Eq 'rule left: calls' ($calls -join ' | ') 'list | remove JLSMOOTH-a-in | remove JLSMOOTH-a-out | list | deadman 60'
    Eq 'rule left: rules left, task removed' ('{0} {1}' -f $c.RulesLeft, $c.TaskRemoved) '1 False'
    Ok 'rule left: noted' ($c.Note -like '*JLSMOOTH-a-in*cleanup task kept*') $c.Note

    # Removing one rule throws: the other is still removed, the task stays.
    $calls.Clear(); $present.Clear(); $present.AddRange($two); $cfg.Keep = 'JLSMOOTH-a-in'; $cfg.Throw = 'JLSMOOTH-a-in'
    $c = $null
    try { $c = & $OutageMod { param($b) Invoke-JlsCleanup -Backend $b } $fake } catch { Write-Host ('threw: ' + $_.Exception.Message) }
    Ok 'remove throws: no exception' ($c -ne $null)
    Eq 'remove throws: calls' ($calls -join ' | ') 'list | remove JLSMOOTH-a-in | remove JLSMOOTH-a-out | list | deadman 60'
    Eq 'remove throws: rules left, task removed' ('{0} {1}' -f $c.RulesLeft, $c.TaskRemoved) '1 False'
    Ok 'remove throws: noted' ($c.Note -like '*fake remove failure*') $c.Note
}

Section 'outage set run by the runner, with a fake firewall' {
    Eq 'outage csv header = analyzer header' (& $OutageMod { $JlsOutageHeader }) ([JlSmooth.Analyzer]::OutageHeader)
    $calls = New-Object 'System.Collections.Generic.List[string]'
    $present = New-Object 'System.Collections.Generic.List[string]'
    $cfg = @{ FailOut = 0; KeepIn = 0; N = 0; AliveFor = 1000; AliveCalls = 0 }
    $fake = @{}
    $fake.AddRule = { param($Name, $Program, $Direction) if ($Direction -eq 'Inbound') { $cfg.N++ }; $calls.Add('add ' + $Name); if ($cfg.FailOut -eq $cfg.N -and $Direction -eq 'Outbound') { throw 'fake add failure' }; $present.Add($Name) }.GetNewClosure()
    $fake.RemoveRule = { param($Name) $calls.Add('remove ' + $Name); if (-not ($cfg.KeepIn -eq $cfg.N -and $Name -like '*-in')) { [void]$present.Remove($Name) } }.GetNewClosure()
    $fake.ListRules = { foreach ($n in $present) { $n } }.GetNewClosure()
    $fake.DeadMan = { param($s) $calls.Add('deadman ' + $s); 'ok' }.GetNewClosure()
    $fake.UnregisterDeadMan = { $calls.Add('unregister') }.GetNewClosure()
    $alive = { $cfg.AliveCalls++; $cfg.AliveCalls -le $cfg.AliveFor }.GetNewClosure()
    $csv = Join-Path $Work 'sched\A-outage.csv'
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $csv) | Out-Null
    function Run-Set([double[]]$d, [double]$gap) {
        $calls.Clear(); $present.Clear(); $cfg.N = 0; $cfg.AliveCalls = 0
        if (Test-Path -LiteralPath $csv) { Remove-Item -LiteralPath $csv }
        return (& $OutageMod { param($b, $d, $g, $c, $a) Invoke-JlsOutageSchedule -Backend $b -App 'jerislink' -Program 'C:\x\viewer.exe' -Durations $d -GapSeconds $g -CsvPath $c -Alive $a } $fake $d $gap $csv $alive)
    }
    function Csv-Lines { return @([System.IO.File]::ReadAllLines($csv) | Where-Object { $_ }) }

    # Every outage done, a gap after each, the CSV the analyzer reads.
    $t0 = [System.Diagnostics.Stopwatch]::StartNew()
    $r = Run-Set @(0.1, 0.2) 0.6
    $el = $t0.Elapsed.TotalSeconds
    Eq 'all ok: code / done / note' ('{0} {1} [{2}]' -f $r.Code, $r.Done, $r.Note) '0 2 []'
    Eq 'all ok: calls' ($calls -join ' | ') ('deadman 60 | add JLSMOOTH-jerislink-in | add JLSMOOTH-jerislink-out | remove JLSMOOTH-jerislink-out | remove JLSMOOTH-jerislink-in | ' +
        'deadman 60 | add JLSMOOTH-jerislink-in | add JLSMOOTH-jerislink-out | remove JLSMOOTH-jerislink-out | remove JLSMOOTH-jerislink-in')
    Ok ('all ok: outages and gaps take about 1.5 s [' + $el.ToString('F2', $Inv) + ']') ($el -ge 1.45 -and $el -lt 4)
    Ok ('all ok: the probe was asked during the gaps [' + $cfg.AliveCalls + ']') ($cfg.AliveCalls -ge 4)
    $l = @(Csv-Lines)
    Eq 'all ok: csv lines' $l.Count 3
    Eq 'all ok: csv header' $l[0] ([JlSmooth.Analyzer]::OutageHeader)
    $rows = @($l | ConvertFrom-Csv)
    Eq 'all ok: rows n / seconds' (($rows | ForEach-Object { $_.n + '/' + $_.seconds }) -join ' ') '1/0.1 2/0.2'
    Ok 'all ok: block times in order' ([long]$rows[0].t_block_qpc -gt 0 -and [long]$rows[0].t_unblock_qpc -gt [long]$rows[0].t_block_qpc -and [long]$rows[1].t_block_qpc -gt [long]$rows[0].t_unblock_qpc)
    Eq 'all ok: rules added / left / note' (($rows | ForEach-Object { $_.rules_added + '/' + $_.rules_left + '/' + $_.note }) -join ' ') '2/0/ 2/0/'

    # A block that did not happen: the set stops there.
    $cfg.FailOut = 1
    $r = Run-Set @(0.1, 0.1, 0.1) 0.2
    Eq 'failed block: code / done' ('{0} {1}' -f $r.Code, $r.Done) '1 1'
    Ok 'failed block: noted' ($r.Note -like 'outage 1: the block did not happen*fake add failure*') $r.Note
    $l = @(Csv-Lines)
    Eq 'failed block: csv has the one row' $l.Count 2
    Ok 'failed block: no block time in the row' ($l[1] -like '1,0.1,0,*') $l[1]
    $cfg.FailOut = 0

    # A rule left after outage 2: stop, code 2, and say how to remove it.
    $cfg.KeepIn = 2
    $r = Run-Set @(0.1, 0.1, 0.1) 0.2
    Eq 'rule left: code / done' ('{0} {1}' -f $r.Code, $r.Done) '2 2'
    Ok 'rule left: says to run -Cleanup' ($r.Note -like 'firewall rules left after outage 2*-Cleanup*') $r.Note
    Eq 'rule left: no third outage' (@($calls | Where-Object { $_ -like 'deadman*' }).Count) 2
    Ok 'rule left: row says 1 left' (@(Csv-Lines)[2] -like '2,0.1,*,2,1,rules left: JLSMOOTH-jerislink-in') (@(Csv-Lines)[2])
    $cfg.KeepIn = 0

    # The probe stops: no further outage.
    $cfg.AliveFor = 0
    $r = Run-Set @(0.1, 0.1) 0.2
    Eq 'probe gone before: code / done / note' ('{0} {1} [{2}]' -f $r.Code, $r.Done, $r.Note) '0 0 [the probe stopped before outage 1]'
    Eq 'probe gone before: no rule touched' ($calls -join ' | ') ''
    Eq 'probe gone before: csv has the header only' (@(Csv-Lines).Count) 1
    $cfg.AliveFor = 1
    $r = Run-Set @(0.1, 0.1) 5
    Eq 'probe gone in the gap: code / done / note' ('{0} {1} [{2}]' -f $r.Code, $r.Done, $r.Note) '0 1 [the probe stopped after outage 1]'
    $cfg.AliveFor = 1000

    # Files written whole: the old copy is replaced, no tmp file left.
    $f = Join-Path $Work 'sched\x.end'
    & $OutageMod { param($p) Write-JlsFile $p "code=1`n" } $f
    & $OutageMod { param($p) Write-JlsFile $p "code=0`nnote=done`n" } $f
    Eq 'whole-file write: new content' ([System.IO.File]::ReadAllText($f)) "code=0`nnote=done`n"
    Ok 'whole-file write: no tmp file left' (-not (Test-Path -LiteralPath ($f + '.tmp')))
}

Section 'outage script: who can change what the cleanup task runs' {
    function Ace($sid, [int]$rights, $kind, [bool]$allow = $true, [bool]$io = $false) {
        & $OutageMod { param($s, $r, $k, $a, $i) Test-JlsAce -Sid $s -Rights $r -Allow $a -InheritOnly $i -Kind $k } $sid $rights $kind $allow $io
    }
    Eq 'Users modify on the file' (Ace 'S-1-5-32-545' 0x1301BF 'file') $true
    Eq 'Users read and execute on the file' (Ace 'S-1-5-32-545' 0x1200A9 'file') $false
    Eq 'Administrators full control' (Ace 'S-1-5-32-544' 0x1F01FF 'file') $false
    Eq 'SYSTEM full control' (Ace 'S-1-5-18' 0x1F01FF 'dir') $false
    Eq 'TrustedInstaller full control' (Ace 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464' 0x1F01FF 'dir') $false
    Eq 'Authenticated Users create folders on the drive root' (Ace 'S-1-5-11' 0x4 'root') $false
    Eq 'Authenticated Users delete children on the drive root' (Ace 'S-1-5-11' 0x40 'root') $true
    Eq 'Authenticated Users create files next to the exe' (Ace 'S-1-5-11' 0x2 'dir') $true
    Eq 'a user may delete a folder further up' (Ace 'S-1-5-21-1-2-3-1001' 0x10000 'parent') $true
    Eq 'a user may create files further up (no effect)' (Ace 'S-1-5-21-1-2-3-1001' 0x2 'parent') $false
    Eq 'inherit-only modify does not count' (Ace 'S-1-5-32-545' 0x1301BF 'file' $true $true) $false
    Eq 'deny does not count' (Ace 'S-1-5-32-545' 0x1301BF 'file' $false $false) $false
    Eq 'generic all counts' (Ace 'S-1-5-32-545' 0x10000000 'parent') $true
    Eq 'generic read and execute does not' (Ace 'S-1-5-32-545' -1610612736 'dir') $false

    $ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    $bad = @(& $OutageMod { param($p) Get-JlsWriteProblems $p } $ps)
    Ok ('powershell.exe and its folders: admins only [' + ($bad -join '; ') + ']') ($bad.Count -eq 0)
    $file = Join-Path $Work 'acl\viewer.exe'
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $file) | Out-Null
    [System.IO.File]::WriteAllText($file, 'x')
    $acl = Get-Acl -LiteralPath $file
    $users = New-Object System.Security.Principal.SecurityIdentifier 'S-1-5-32-545'
    $acl.AddAccessRule((New-Object System.Security.AccessControl.FileSystemAccessRule($users, 'Modify', 'Allow')))
    Set-Acl -LiteralPath $file -AclObject $acl
    $bad = @(& $OutageMod { param($p) Get-JlsWriteProblems $p } $file)
    Ok ('a file Users may modify is caught [' + ($bad -join '; ') + ']') (@($bad | Where-Object { $_ -like ($file + ': S-1-5-32-545 *') }).Count -ge 1)

    # What an elevated jlsmooth-run.ps1 -Mode outage relies on: the scripts
    # it runs and the root folder it writes the run into, with every folder
    # above them (a folder others may delete or rename can be swapped).
    $sys = Join-Path $env:SystemRoot 'System32'
    $bad = @(& $OutageMod { param($s, $r) Get-JlsRunnerProblems -Scripts $s -Root $r } @($ps) $sys)
    Ok ('runner layout: System32 scripts and root, admins only [' + ($bad -join '; ') + ']') ($bad.Count -eq 0)
    $bad = @(& $OutageMod { param($s, $r) Get-JlsRunnerProblems -Scripts $s -Root $r } @($ps, $file) $sys)
    Ok ('runner layout: a script others may change is caught [' + ($bad -join '; ') + ']') (@($bad | Where-Object { $_ -like ($file + ': S-1-5-32-545 *') }).Count -ge 1)
    $bad = @(& $OutageMod { param($s, $r) Get-JlsRunnerProblems -Scripts $s -Root $r } @($ps) $Work)
    Ok ('runner layout: a root others may write to is caught [' + ($bad -join '; ') + ']') (@($bad | Where-Object { $_ -like ($Work + ': S-1-5-*') }).Count -ge 1)
    Eq 'runner layout: one line per problem' (@($bad | Select-Object -Unique).Count) $bad.Count
}

Section 'outage script with the real Windows Firewall' {
    $admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    if ($NoFirewall -or -not $admin) { Write-Host ('skipped (NoFirewall ' + $NoFirewall + ', admin ' + $admin + ')'); return }
    $b = & $OutageMod { New-JlsFirewallBackend }
    $prog = Join-Path $Work 'none\viewer.exe'
    & $b.AddRule 'JLSMOOTH-test-in' $prog 'Inbound' | Out-Null
    & $b.AddRule 'JLSMOOTH-test-out' $prog 'Outbound' | Out-Null
    $l = @(& $b.ListRules)
    Ok ('rules listed: ' + ($l -join ' ')) (($l -contains 'JLSMOOTH-test-in') -and ($l -contains 'JLSMOOTH-test-out'))
    $fw = New-Object -ComObject HNetCfg.FwPolicy2
    $ri = $null; $ro = $null
    foreach ($x in $fw.Rules) { if ($x.Name -eq 'JLSMOOTH-test-in') { $ri = $x }; if ($x.Name -eq 'JLSMOOTH-test-out') { $ro = $x } }
    Ok 'inbound rule: UDP, block, inbound, program, enabled' ($ri -and $ri.Protocol -eq 17 -and $ri.Action -eq 0 -and $ri.Direction -eq 1 -and $ri.ApplicationName -ieq $prog -and $ri.Enabled)
    Ok 'outbound rule: UDP, block, outbound' ($ro -and $ro.Protocol -eq 17 -and $ro.Action -eq 0 -and $ro.Direction -eq 2)
    $nf = @(Get-NetFirewallRule -Group 'JLSMOOTH' -ErrorAction SilentlyContinue)
    Eq 'NetSecurity sees the group' $nf.Count 2
    & $b.RemoveRule 'JLSMOOTH-test-out' | Out-Null
    & $b.RemoveRule 'JLSMOOTH-test-in' | Out-Null
    Eq 'rules removed' @(& $b.ListRules).Count 0

    $r = & $OutageMod { param($b, $p) Invoke-JlsOutage -Backend $b -App 'test' -Program $p -Seconds 0.3 } $b $prog
    Eq 'real outage: rules added / left' ('{0}/{1} {2}' -f $r.RulesAdded, $r.RulesLeft, $r.Note) '2/0 '
    $ms = ($r.TUnblock - $r.TBlock) * 1000.0 / [System.Diagnostics.Stopwatch]::Frequency
    Ok ('real outage: blocked ' + [math]::Round($ms) + ' ms (300 asked)') ($ms -ge 295 -and $ms -lt 800)
    $ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    $task = Get-ScheduledTask -TaskName 'JLSmoothCleanup' -TaskPath '\' -ErrorAction SilentlyContinue
    Ok 'dead-man task registered as SYSTEM' ($task -and $task.Principal.UserId -eq 'SYSTEM')
    if ($task) {
        Eq 'dead-man task runs powershell.exe from System32' $task.Actions[0].Execute $ps
        $a = $task.Actions[0].Arguments
        Ok ('dead-man task runs a fixed inline command, no script file [' + $a + ']') (($a -match '-EncodedCommand ') -and ($a -notmatch '\.ps1|-File'))
    }

    # The dead-man task, run now as SYSTEM, removes JLSMOOTH rules.
    Eq 'dead-man registered and read back' (@(& $b.DeadMan 300) -join ' ') 'ok'
    & $b.AddRule 'JLSMOOTH-dm-in' $prog 'Inbound' | Out-Null
    Start-ScheduledTask -TaskName 'JLSmoothCleanup' -TaskPath '\'
    $t0 = Get-Date
    do { Start-Sleep -Milliseconds 500; $info = Get-ScheduledTaskInfo -TaskName 'JLSmoothCleanup' -TaskPath '\' }
    while (((Get-Date) - $t0).TotalSeconds -lt 60 -and ($info.LastTaskResult -eq 267011 -or $info.LastTaskResult -eq 267009 -or @(& $b.ListRules).Count -gt 0))
    Eq 'dead-man task ran as SYSTEM: exit code' $info.LastTaskResult 0
    Eq 'dead-man task removed the rule' @(& $b.ListRules).Count 0

    # A cleanup task changed after registration is caught.
    $other = New-ScheduledTaskAction -Execute $ps -Argument ('-NoProfile -File "' + (Join-Path $Work 'other.ps1') + '"')
    $trig = New-ScheduledTaskTrigger -Once -At ((Get-Date).AddMinutes(10))
    $prin = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
    Register-ScheduledTask -TaskName 'JLSmoothCleanup' -TaskPath '\' -Action $other -Trigger $trig -Principal $prin -Force | Out-Null
    $want = & $OutageMod { Get-JlsCleanupArguments }
    $v = & $OutageMod { param($a) Test-JlsCleanupTask -Arguments $a -NotAfter ((Get-Date).AddHours(1)) } $want
    Ok ('a changed cleanup task is caught [' + $v + ']') ($v -ne 'ok' -and $v -like '*arguments*')
    Unregister-ScheduledTask -TaskName 'JLSmoothCleanup' -TaskPath '\' -Confirm:$false
    $v = & $OutageMod { param($a) Test-JlsCleanupTask -Arguments $a -NotAfter ((Get-Date).AddHours(1)) } $want
    Eq 'a missing cleanup task is caught' $v 'not registered'

    $o = & $ps -NoProfile -ExecutionPolicy Bypass -File $OutageScript -Program $prog -App cli -Seconds 0.2
    Eq 'script mode: one outage exits 0' $LASTEXITCODE 0
    Ok ('script mode output: ' + (@($o) -join ' ')) ((@($o) -join ' ') -match 'rules_added=2 rules_left=0')
    & $b.AddRule 'JLSMOOTH-left-in' $prog 'Inbound' | Out-Null
    $o = & $ps -NoProfile -ExecutionPolicy Bypass -File $OutageScript -Cleanup
    Eq '-Cleanup exit' $LASTEXITCODE 0
    Eq '-Cleanup output' (@($o) -join ' ') 'JLSMOOTH rules left: 0; cleanup task removed'
    Eq '-Cleanup removed the left rule' @(& $b.ListRules).Count 0
    Ok '-Cleanup removed the cleanup task' (-not (Get-ScheduledTask -TaskName 'JLSmoothCleanup' -TaskPath '\' -ErrorAction SilentlyContinue))
    $o = & $ps -NoProfile -ExecutionPolicy Bypass -File $OutageScript -List
    Eq '-List prints nothing' (@($o) -join ' ') ''
}

# --------------------------------------------------------------- scripts
Section 'scripts parse; runner matches probe parameters' {
    $files = @('jlsmooth.ps1', 'jlsmooth-run.ps1', 'jlsmooth-analyze.ps1', 'jlsmooth-outage.ps1', 'test\run-tests.ps1')
    $asts = @{}
    foreach ($f in $files) {
        $tokens = $null; $errs = $null
        $asts[$f] = [System.Management.Automation.Language.Parser]::ParseFile((Join-Path $Here $f), [ref]$tokens, [ref]$errs)
        Ok ('parses: ' + $f) ($errs.Count -eq 0) (($errs | ForEach-Object { $_.Message + ' line ' + $_.Extent.StartLineNumber }) -join '; ')
    }
    function Params($ast, [string[]]$skip) {
        $o = @()
        foreach ($p in $ast.ParamBlock.Parameters) {
            $n = $p.Name.VariablePath.UserPath
            if ($skip -contains $n) { continue }
            $d = $(if ($p.DefaultValue) { $p.DefaultValue.Extent.Text } else { '' })
            $a = @($p.Attributes | ForEach-Object { $_.Extent.Text }) -join ''
            $o += ($n + '=' + $d + ' ' + $a)
        }
        return $o
    }
    $pp = Params $asts['jlsmooth.ps1'] @('ArgsFile', 'LogFile', 'DoneFile', 'ReadyFile', 'EndFile')
    $rp = Params $asts['jlsmooth-run.ps1'] @('TaskTimeoutMin')
    Eq 'runner parameters = probe parameters (names, types, defaults, order)' ($rp -join "`n") ($pp -join "`n")

    # The probe task has run level Limited (it never asks for elevation); the
    # firewall work stays in the elevated runner and the SYSTEM cleanup task.
    $prin = @($asts['jlsmooth-run.ps1'].FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.GetCommandName() -eq 'New-ScheduledTaskPrincipal' }, $true))
    Eq 'runner registers one task principal' $prin.Count 1
    $level = ''
    if ($prin.Count -eq 1) {
        $el = $prin[0].CommandElements
        for ($i = 0; $i -lt $el.Count - 1; $i++) {
            if ($el[$i] -is [System.Management.Automation.Language.CommandParameterAst] -and $el[$i].ParameterName -eq 'RunLevel') { $level = $el[$i + 1].Extent.Text }
        }
    }
    Eq 'probe task run level' $level 'Limited'
    $probeText = [System.IO.File]::ReadAllText((Join-Path $Here 'jlsmooth.ps1'))
    Ok 'the probe does not load the outage script' (-not $probeText.Contains('jlsmooth-outage.ps1'))
    Ok 'the probe has no firewall backend' (-not $probeText.Contains('New-JlsFirewallBackend'))
}

Section 'probe outage mode only runs under the runner' {
    $ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    $log = Join-Path $Work 'outage-direct.log'
    $o = & $ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Here 'jlsmooth.ps1') -Mode outage -App jerislink -Root $Work -Run outage-direct -LogFile $log
    Eq 'outage without the runner: exit' $LASTEXITCODE 2
    $text = $(if (Test-Path -LiteralPath $log) { [System.IO.File]::ReadAllText($log) } else { '' })
    Ok 'outage without the runner: says to use jlsmooth-run.ps1' ($text -match 'ERROR: outage runs through jlsmooth-run\.ps1') $text

    # The elevated runner refuses an outage when others could change or
    # swap its scripts or the run root (here: the CI checkout and a temp
    # folder Authenticated Users may modify), before it starts the probe.
    $admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    if (-not $admin) { Write-Host 'runner layout check skipped (not admin)'; return }
    $o = @(& $ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Here 'jlsmooth-run.ps1') -Mode outage -Root $Work -Run outage-unsafe -TaskTimeoutMin 1)
    Eq 'elevated runner, layout others can change: exit' $LASTEXITCODE 2
    Ok 'elevated runner, layout others can change: says why' (($o -join ' ') -match 'only admins can change') ($o -join ' | ')
    Ok 'elevated runner, layout others can change: probe not started' (-not (Test-Path -LiteralPath (Join-Path $Work 'outage-unsafe\task')))
}

Write-Host ''
Write-Host ('passed ' + $script:Passes + ', failed ' + $script:Fails)
if ($script:Fails -gt 0) { exit 1 }
exit 0
