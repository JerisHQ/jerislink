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
  - the outage set binds the app (from -App) and the session (the console
    session the runner checked itself); the ready file only says ready and
    a value in it that differs stops the set; the probe keeps its own copy
    of the outage CSV and the runner compares it with its own
  - which accounts get an elevated token at run level Limited (UAC off, or
    the built-in Administrator without FilterAdministratorToken); exit codes
    the runner reads from the probe
  - integrity levels: a key from the probe only reaches a window at the same
    or a lower level
  - run folders the elevated runner makes (needs admin): Administrators own
    them, the runner keeps its own files in <Run>-runner (the probe may only
    read it), a probe with a filtered token may modify <Run> and an
    elevated probe gets no grant at all; a junction is refused; -Run must
    name one plain folder right under -Root that is not a runner folder
    (no path, device name, trailing dot or space, 8.3 short name or
    -runner), and a bad name or a junction, file or open permission already
    there is refused before anything is made or any permission changes; an
    old run folder is used again only when Administrators own it, it has
    the OWNER RIGHTS rule and nobody else may change it, checked before
    anything in it is looked at
  - an elevated probe refuses to read arguments, scripts or folders anyone
    but admins may change (needs admin; uses an admin-only copy of the tools
    under ProgramData, removed at the end); reusing an old run, it refuses
    a junction, link or open permission among the run's entries (png
    folder, Edge profile, map and current files) before it writes, and
    checks each file or folder below the root just before it uses it
  - -Set is one plain name (the -Run rule) and a path is in a folder only
    below it; elevated, a -Set that leaves the run (..\x, a full path,
    another run) or a -LogFile, -DoneFile, -ReadyFile outside the run or
    an -EndFile or -OutageFile outside its runner folder is refused with
    exit 4 before anything is made (no run folder, no log, nothing new in
    the root or the other run), and so is an app in an old current.txt
    that is not one of the three; the runner refuses such a -Set too
  - all scripts parse; jlsmooth-run.ps1 has the same parameters as
    jlsmooth.ps1 and registers the probe task with run level Limited; the probe
    never loads the outage script and refuses outage mode without the runner;
    the elevated runner refuses scripts or a run root others may change and
    an outage set without -App
  - junctions and links on the way (needs admin): -Root a junction or under
    one is refused by the guard and the runner before anything is made or
    any permission changes (SDDL and listing compared), and no owner or rule
    change goes through one; an old runner folder that already has the
    expected rules is still checked for links in it; whole-file writes make
    a new tmp file of their own each time and never write through a link
    or hard link; with -Base a write checks the file and its tmp file on the
    way; what the elevated runner reads from the probe (ready file, the
    probe's copy of the outage CSV, log, done file) is read through one
    handle per folder and file, a link refused, not followed, with a size
    cap: a folder or file swapped for a link after the check is refused
  - elevated, the console-session helper and the probe's JlSmooth.cs compile
    only in an admin-only folder (not in %TMP%), and the runner and the probe
    load modules only from the system module folder (a module put on
    PSModulePath is not loaded)
  - every place the runner, the outage script, the guard and the probe read
    a file, write, make or list a folder, change an owner or rule, delete,
    load, compile or parse code, start a program, register a task or read
    or set an environment variable (found in their code, nothing runs), and
    every file call and DllImport in JlSmooth.cs, is on a list with the
    check it goes through; a new one fails until added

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
# frame is what $st.Flip says. A digit that reaches the page switches its mode
# and empties its lag mean ($st.Lag, in 0.1 ms). Optional: the first $st.Lost
# digits never reach the page, $st.Late frames after a digit still show the
# page as it was, $st.Old frames after a digit were on the screen before it,
# and with $st.Frozen no new frame comes.
function New-FakeProbe($st) {
    $p = New-Object JlSmooth.Probe
    $p.Target = [IntPtr]1
    $p.Source = [Func[int, JlSmooth.FrameRec]] {
        param([int]$ms)
        Start-Sleep -Milliseconds 3
        if ($st['Frozen']) { return $null }
        $r = New-Object JlSmooth.FrameRec
        $r.Qpc = [System.Diagnostics.Stopwatch]::GetTimestamp(); $r.Accum = 1
        if ($st['OldLeft'] -gt 0) { $st['OldLeft']--; $r.Qpc = $st['PressedAt'] - [JlSmooth.Probe]::Freq }
        elseif ($st['LateLeft'] -gt 0) { $st['LateLeft']-- }
        elseif ($null -ne $st['Next']) { $st.Mode = $st['Next']; $st['Lag'] = 0; $st['Next'] = $null }
        $r.R = New-Object JlSmooth.FrameRead
        $st.Id = ($st.Id + 1) -band 0xFFFF
        $r.R.Valid = $true; $r.R.Id16 = [uint32]$st.Id; $r.R.Mode = $st.Mode; $r.R.PatchLuma = 250; $r.R.Keys = 3
        $r.R.Lag10 = [int]$st['Lag']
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
    $p.TapNow = [Action[uint16, int]] {
        param($s, $hold)
        $st.Digits++
        if (-not $st['PressedAt']) { $st['PressedAt'] = [System.Diagnostics.Stopwatch]::GetTimestamp() }
        $st['OldLeft'] = [int]$st['Old']; $st['LateLeft'] = [int]$st['Late']
        if ($st.Digits -gt [int]$st['Lost']) { $st['Next'] = $(if ($s -eq 0x0B) { 0 } else { [int]$s - 1 }) }
    }.GetNewClosure()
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

# The page is in mode 0 with the mean of an earlier set (12.0 ms), and the
# next set is mode 0 too: only the empty mean tells the new set from the old.
Section 'new set in the same page mode: waits for the empty lag mean' {
    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'ok'; Lag = 120 }
    $p = New-FakeProbe $st
    [void]$p.Next(20)
    Eq 'same mode: the mean of the set before shows' $p.LastValid.R.Lag10 120
    Eq 'same mode: a new set' $p.SetMode(0, 1000) $true
    Eq 'same mode: one digit, an empty mean' ([string]$st.Digits + ' ' + $p.LastValid.R.Lag10) '1 0'

    # Frames sent before the page got the digit still come in after it.
    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'ok'; Lag = 120; Late = 10 }
    $p = New-FakeProbe $st
    [void]$p.Next(20)
    Eq 'old frames: a new set' $p.SetMode(0, 1400) $true
    Eq 'old frames: all 10 passed over, one digit, an empty mean' ([string]$st.Id + ' ' + $st.Digits + ' ' + $p.LastValid.R.Lag10) '12 1 0'

    # A frame that was on the screen before the key says nothing about the
    # key, not even with the wanted mode and an empty mean.
    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'ok'; Lag = 0; Old = 10 }
    $p = New-FakeProbe $st
    [void]$p.Next(20)
    Eq 'frames from before the key: a new set' $p.SetMode(0, 1400) $true
    Eq 'frames from before the key: all 10 passed over' ([string]$st.Id + ' ' + ($p.LastValid.Qpc -gt $st['PressedAt'])) '12 True'

    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'ok'; Lag = 120; Lost = 1 }
    $p = New-FakeProbe $st
    [void]$p.Next(20)
    Eq 'lost digit: a new set' $p.SetMode(0, 6000) $true
    Eq 'lost digit: sent again, an empty mean' ([string]$st.Digits + ' ' + $p.LastValid.R.Lag10) '2 0'

    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'ok'; Lag = 120; Lost = 99 }
    $p = New-FakeProbe $st
    [void]$p.Next(20)
    Eq 'every digit lost: no new set' $p.SetMode(0, 1800) $false
    Eq 'every digit lost: sent twice, the old mean still shows' ([string]$st.Digits + ' ' + $p.LastValid.R.Lag10) '2 120'

    $st = @{ Id = 0; Mode = 0; Taps = 0; Digits = 0; Focuses = 0; Fg = $true; FocusOk = $true; Flip = 'ok'; Lag = 0 }
    $p = New-FakeProbe $st
    [void]$p.Next(20)
    $st['Frozen'] = $true
    Eq 'no new frame after the digit: no new set' $p.SetMode(0, 400) $false
}

# ---------------------------------------------------------------- outage
$OutageScript = Join-Path $Here 'jlsmooth-outage.ps1'
$OutageMod = New-Module -Name jlsmooth-outage-test -ScriptBlock { param($p) . $p } -ArgumentList $OutageScript
# What the elevated runner and an elevated probe check before they read or
# write anything (a missing file fails the sections that use it).
$GuardMod = $null
try { $GuardMod = New-Module -Name jlsmooth-guard-test -ScriptBlock { param($p) . $p } -ArgumentList (Join-Path $Here 'jlsmooth-guard.ps1') }
catch { Write-Host ('could not load jlsmooth-guard.ps1: ' + $_.Exception.Message) }
$Ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$IsAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

# Elevated: a layout only admins can change, as runbook step R0b makes it
# (owner Administrators; Administrators and SYSTEM full control, Users read),
# with a copy of the tools in bin. Removed at the end.
$Safe = ''
if ($IsAdmin) {
    $Safe = Join-Path $env:ProgramData ('jlsmooth-test-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
    New-Item -ItemType Directory -Path (Join-Path $Safe 'bin') | Out-Null
    & icacls $Safe /inheritance:r /grant:r '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-545:(OI)(CI)RX' | Out-Null
    if ($LASTEXITCODE -ne 0) { throw ('icacls on ' + $Safe + ' failed') }
    Get-ChildItem -LiteralPath $Here -File | Where-Object { @('.ps1', '.cs', '.json', '.html') -contains $_.Extension } | Copy-Item -Destination (Join-Path $Safe 'bin')
    & icacls $Safe /setowner '*S-1-5-32-544' /T /C | Out-Null
    if ($LASTEXITCODE -ne 0) { throw ('icacls /setowner on ' + $Safe + ' failed') }
    Write-Host ('admin-only layout ' + $Safe)
}
# The guard's native helper (handle reads, new admin-owned folders)
# compiles once per process; elevated, only in a folder only admins can
# change, as the runner compiles it in -Root.
if ($GuardMod -and $Safe) {
    try { & $GuardMod { param($d) Initialize-JlsNative -TempDir $d } $Safe }
    catch { Write-Host ('could not compile the guard helper: ' + $_.Exception.Message) }
}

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
    Eq 'whole-file write: no tmp file left' @(Get-ChildItem -LiteralPath (Split-Path -Parent $f) -Force -Name | Where-Object { $_ -like 'x.end*.tmp' }).Count 0

    # A new outage call of the same run starts from the header only: the row
    # an earlier call left in the file (same name) is gone before the probe
    # can read it.
    $old = Join-Path $Work 'sched\B-outage.csv'
    [System.IO.File]::WriteAllText($old, ([JlSmooth.Analyzer]::OutageHeader + "`n1,1,1000,2000,2,0,`n"))
    & $OutageMod { param($p) Reset-JlsOutageCsv -CsvPath $p } $old
    Eq 'reset: the earlier row is gone, the header stays' ([System.IO.File]::ReadAllText($old)) ([JlSmooth.Analyzer]::OutageHeader + "`n")
    $new = Join-Path $Work 'sched\B2-outage.csv'
    & $OutageMod { param($p) Reset-JlsOutageCsv -CsvPath $p } $new
    Eq 'reset with no file yet: the header only' ([System.IO.File]::ReadAllText($new)) ([JlSmooth.Analyzer]::OutageHeader + "`n")
    Eq 'reset: no tmp file left' @(Get-ChildItem -LiteralPath (Split-Path -Parent $old) -Force -Name | Where-Object { $_ -like 'B*-outage.csv*.tmp' }).Count 0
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
    if ($Safe) {
        $bad = @(& $OutageMod { param($s, $r) Get-JlsRunnerProblems -Scripts $s -Root $r } @($ps) $Safe)
        Ok ('runner layout: System32 scripts and an admin-only root [' + ($bad -join '; ') + ']') ($bad.Count -eq 0)
    }
    # System32 gives CREATOR OWNER full control of what is made in it, so it
    # is not a root the runner accepts.
    $bad = @(& $OutageMod { param($s, $r) Get-JlsRunnerProblems -Scripts $s -Root $r } @($ps) $sys)
    Ok ('runner layout: System32 as the root is refused [' + ($bad -join '; ') + ']') (@($bad | Where-Object { $_ -like ($sys + ': S-1-3-0 * on what is made in it') }).Count -ge 1)
    $bad = @(& $OutageMod { param($s, $r) Get-JlsRunnerProblems -Scripts $s -Root $r } @($ps, $file) $sys)
    Ok ('runner layout: a script others may change is caught [' + ($bad -join '; ') + ']') (@($bad | Where-Object { $_ -like ($file + ': S-1-5-32-545 *') }).Count -ge 1)
    $bad = @(& $OutageMod { param($s, $r) Get-JlsRunnerProblems -Scripts $s -Root $r } @($ps) $Work)
    Ok ('runner layout: a root others may write to is caught [' + ($bad -join '; ') + ']') (@($bad | Where-Object { $_ -like ($Work + ': S-1-5-*') }).Count -ge 1)
    Eq 'runner layout: one line per problem' (@($bad | Select-Object -Unique).Count) $bad.Count
}

Section 'outage set: the runner binds app and session; the ready file only says ready' {
    $dir = Join-Path $Work 'bind'
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $ready = Join-Path $dir 'x.ready'
    function Ready($text) {
        if ($null -eq $text) { if (Test-Path -LiteralPath $ready) { Remove-Item -LiteralPath $ready } }
        else { [System.IO.File]::WriteAllText($ready, $text) }
    }
    function Why([string]$a, [int]$s) { return [string](& $OutageMod { param($p, $a, $s) Test-JlsReady -Path $p -App $a -SessionId $s } $ready $a $s) }
    Ready '{"app":"jerislink","session":3}'
    Eq 'ready file as expected: go' (Why 'jerislink' 3) ''
    Ok 'ready file names another app: stop' ((Why 'parsec' 3) -ne '')
    Ok 'ready file names another session: stop' ((Why 'jerislink' 4) -ne '')
    Ready '{"app":"JerisLink","session":3}'
    Ok 'ready file app differs in case: stop' ((Why 'jerislink' 3) -ne '')
    Ready 'not json'
    Ok 'unreadable ready file: stop' ((Why 'jerislink' 3) -ne '')
    Ready $null
    Ok 'no ready file: stop' ((Why 'jerislink' 3) -ne '')

    # The program comes from the runner's own app and console session, never
    # from the ready file; a ready file that disagrees stops the set before
    # any firewall call.
    $calls = New-Object 'System.Collections.Generic.List[string]'
    $present = New-Object 'System.Collections.Generic.List[string]'
    $asked = New-Object 'System.Collections.Generic.List[string]'
    $fake = @{}
    $fake.AddRule = { param($Name, $Program, $Direction) $calls.Add('add ' + $Name + ' ' + $Program); $present.Add($Name) }.GetNewClosure()
    $fake.RemoveRule = { param($Name) $calls.Add('remove ' + $Name); [void]$present.Remove($Name) }.GetNewClosure()
    $fake.ListRules = { foreach ($n in $present) { $n } }.GetNewClosure()
    $fake.DeadMan = { param($s) $calls.Add('deadman ' + $s); 'ok' }.GetNewClosure()
    $fake.UnregisterDeadMan = { $calls.Add('unregister') }.GetNewClosure()
    $getProgram = { param($a, $s) $asked.Add($a + ' ' + $s); 'C:\x\viewer.exe' }.GetNewClosure()
    $end = Join-Path $dir 'x.end'
    $csv = Join-Path $dir 'A-outage.csv'
    function Run-Bound {
        foreach ($f in @($end, $csv)) { if (Test-Path -LiteralPath $f) { Remove-Item -LiteralPath $f } }
        $calls.Clear(); $present.Clear(); $asked.Clear()
        return (& $OutageMod { param($b, $r, $e, $c, $g) Invoke-JlsRunnerOutages -Backend $b -App 'jerislink' -SessionId 3 -ReadyPath $r -EndPath $e -CsvPath $c -Durations @(0.05) -GapSeconds 0.1 -GetProgram $g } $fake $ready $end $csv $getProgram)
    }
    Ready '{"app":"parsec","session":3}'
    $r = Run-Bound
    Eq 'ready file disagrees: code' $r.Code 2
    Ok ('ready file disagrees: says why [' + $r.Note + ']') ($r.Note -like '*ready*')
    Eq 'ready file disagrees: no firewall call' ($calls -join ' | ') ''
    Eq 'ready file disagrees: no program looked up' $asked.Count 0
    Ok 'ready file disagrees: end file code=2' ((Test-Path -LiteralPath $end) -and [System.IO.File]::ReadAllText($end).StartsWith("code=2`n"))
    Ready '{"app":"jerislink","session":4}'
    $r = Run-Bound
    Eq 'ready file names another session: code / no firewall call' ('{0} [{1}]' -f $r.Code, ($calls -join ' | ')) '2 []'

    Ready '{"app":"jerislink","session":3}'
    $r = Run-Bound
    Eq 'ready file agrees: program asked for the runner''s app and session' ($asked -join ',') 'jerislink 3'
    Eq 'ready file agrees: code / done' ('{0} {1}' -f $r.Code, $r.Done) '0 1'
    Eq 'ready file agrees: rules for that program' ($calls -join ' | ') 'deadman 60 | add JLSMOOTH-jerislink-in C:\x\viewer.exe | add JLSMOOTH-jerislink-out C:\x\viewer.exe | remove JLSMOOTH-jerislink-out | remove JLSMOOTH-jerislink-in'
    Eq 'ready file agrees: end file' ([System.IO.File]::ReadAllText($end)) "code=0`nprogram=C:\x\viewer.exe`nnote=`n"
    Eq 'ready file agrees: csv lines' @([System.IO.File]::ReadAllLines($csv) | Where-Object { $_ }).Count 2

    # The console session the runner checks before it starts the probe.
    function Console-Why($s) { return [string](& $OutageMod { param($s) Get-JlsConsoleProblem -Session $s -User 'tester' -Domain 'PC1' } $s) }
    Eq 'console: the user, active' (Console-Why @{ Id = 2; User = 'tester'; Domain = 'PC1'; Active = $true }) ''
    Eq 'console: names compare without case' (Console-Why @{ Id = 2; User = 'TESTER'; Domain = 'pc1'; Active = $true }) ''
    Ok 'console: nobody at the screen' ((Console-Why @{ Id = -1; User = ''; Domain = ''; Active = $false }) -ne '')
    Ok 'console: session 0' ((Console-Why @{ Id = 0; User = 'tester'; Domain = 'PC1'; Active = $true }) -ne '')
    Ok 'console: another user' ((Console-Why @{ Id = 2; User = 'other'; Domain = 'PC1'; Active = $true }) -ne '')
    Ok 'console: disconnected' ((Console-Why @{ Id = 2; User = 'tester'; Domain = 'PC1'; Active = $false }) -ne '')
    # Elevated, it compiles only in a folder only admins can change.
    $ct = ''
    if ($Safe) { $ct = Join-Path $Safe 'console-tmp'; & $GuardMod { param($p) New-JlsAdminFolder -Path $p } $ct }
    $c = & $OutageMod { param($t) Get-JlsConsoleSession -TempDir $t } $ct
    Ok ('console session read: ' + $c.Id + ' ' + $c.Domain + '\' + $c.User + ' active ' + $c.Active) ($c -and $c.Id -ge -1)

    # The outage CSV the probe copies into the run folder must be the one
    # the runner wrote.
    $mine = Join-Path $dir 'runner.csv'
    $copy = Join-Path $dir 'probe.csv'
    [System.IO.File]::WriteAllText($mine, "n,seconds`n1,1.0`n")
    [System.IO.File]::WriteAllText($copy, "n,seconds`n1,1.0`n")
    Eq 'outage csv copy: same bytes' ([string](& $OutageMod { param($a, $b) Test-JlsOutageCopy -RunnerCsv $a -ProbeCsv $b } $mine $copy)) ''
    [System.IO.File]::WriteAllText($copy, "n,seconds`n1,9.0`n")
    Ok 'outage csv copy: changed' (([string](& $OutageMod { param($a, $b) Test-JlsOutageCopy -RunnerCsv $a -ProbeCsv $b } $mine $copy)) -ne '')
    Remove-Item -LiteralPath $copy
    Ok 'outage csv copy: missing' (([string](& $OutageMod { param($a, $b) Test-JlsOutageCopy -RunnerCsv $a -ProbeCsv $b } $mine $copy)) -ne '')
}

Section 'which accounts Windows runs elevated at run level Limited' {
    Ok 'jlsmooth-guard.ps1 loads' ($null -ne $GuardMod)
    function Full($admin, $lua, $fat, $rid) { return (& $GuardMod { param($a, $l, $f, $r) Test-JlsFullToken -Admin $a -Lua $l -Fat $f -Rid500 $r } $admin $lua $fat $rid) }
    Eq 'not an admin: filtered' (Full $false 0 $null $true) $false
    Eq 'UAC off (EnableLUA 0): full token' (Full $true 0 $null $false) $true
    Eq 'UAC on, an admin account: filtered' (Full $true 1 $null $false) $false
    Eq 'UAC on, built-in Administrator (RID 500): full token' (Full $true 1 $null $true) $true
    Eq 'UAC on, RID 500, FilterAdministratorToken 1: filtered' (Full $true 1 1 $true) $false
    Eq 'EnableLUA missing (UAC on), an admin account: filtered' (Full $true $null $null $false) $false
    Eq 'EnableLUA missing, RID 500, FilterAdministratorToken 0: full token' (Full $true $null 0 $true) $true
    $pol = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System'
    $rid500 = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value -like '*-500'
    $want = $IsAdmin -and (($pol.EnableLUA -eq 0) -or ($rid500 -and $pol.FilterAdministratorToken -ne 1))
    Eq ('this account (admin ' + $IsAdmin + ', EnableLUA ' + $pol.EnableLUA + ', RID 500 ' + $rid500 + ', FilterAdministratorToken ' + $pol.FilterAdministratorToken + ')') (& $GuardMod { Test-JlsFullTokenAccount }) $want
    Eq 'exit code from the done file' ((@('0', "1`r`n", ' 2 ', 'x', '') | ForEach-Object { & $GuardMod { param($t) Read-JlsExitCode -Text $t } $_ }) -join ' ') '0 1 2 2 2'
}

Section 'integrity levels: keys only reach a window at the same or a lower level' {
    $mine = [JlSmooth.Ui]::IntegrityLevel($PID)
    Ok ('this process: 0x' + $mine.ToString('X') + ' ' + [JlSmooth.Ui]::LevelName($mine)) ($mine -ge 0x2000)
    if ($IsAdmin) { Eq 'elevated: high' ([JlSmooth.Ui]::LevelName($mine)) 'high' }
    Eq 'no such process: unknown' ([JlSmooth.Ui]::IntegrityLevel(0)) -1
    Eq 'level names' ((@(0x1000, 0x2000, 0x2100, 0x3000, 0x4000, -1) | ForEach-Object { [JlSmooth.Ui]::LevelName($_) }) -join ' ') 'low medium medium+ high system unknown'
    Eq 'probe medium, app high: keys blocked' ([JlSmooth.Ui]::KeysBlocked(0x2000, 0x3000)) $true
    Eq 'probe high, app medium: keys reach it' ([JlSmooth.Ui]::KeysBlocked(0x3000, 0x2000)) $false
    Eq 'same level: keys reach it' ([JlSmooth.Ui]::KeysBlocked(0x2000, 0x2000)) $false
    Eq 'app level unknown: not blocked here (the page mode switch checks keys)' ([JlSmooth.Ui]::KeysBlocked(0x2000, -1)) $false
}

Section 'run folders the elevated runner makes' {
    if (-not $Safe) { Write-Host 'skipped (not admin)'; return }
    $sidType = [System.Security.Principal.SecurityIdentifier]
    function Owner($p) { return (Get-Acl -LiteralPath $p).GetOwner($sidType).Value }
    function Grants($p, $sid) { return @((Get-Acl -LiteralPath $p).GetAccessRules($true, $false, $sidType) | Where-Object { $_.IdentityReference.Value -eq $sid -and $_.AccessControlType -eq 'Allow' } | ForEach-Object { [int]$_.FileSystemRights }) }
    function Problems($p) { return (@(& $GuardMod { param($p) Get-JlsWriteProblems -Path $p -Kind dir } $p) -join '; ') }
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $write = 0x2 -bor 0x4 -bor 0x40 -bor 0x10000 -bor 0x40000 -bor 0x80000

    # The probe runs elevated too: both folders admins only.
    $f = & $GuardMod { param($r, $s) New-JlsRunFolders -Root $r -Run 'full' -ProbeSid $s -ProbeElevated $true } $Safe $me
    Eq 'probe elevated: folders' ($f.RunDir + ' ' + $f.RunnerDir) ((Join-Path $Safe 'full') + ' ' + (Join-Path $Safe 'full-runner'))
    Eq 'probe elevated: no problems' (@($f.Problems) -join '; ') ''
    Eq 'probe elevated: run folder admins only' (Problems $f.RunDir) ''
    Eq 'probe elevated: runner folder admins only' (Problems $f.RunnerDir) ''
    Eq 'probe elevated: owners Administrators' ((Owner $f.RunDir) + ' ' + (Owner $f.RunnerDir)) 'S-1-5-32-544 S-1-5-32-544'
    Eq 'probe elevated: the user gets no write grant on the run folder' @(Grants $f.RunDir $me | Where-Object { ($_ -band $write) -ne 0 }).Count 0
    $ownerRights = @(Grants $f.RunnerDir 'S-1-3-4')
    Ok 'runner folder: OWNER RIGHTS may only read' ($ownerRights.Count -ge 1 -and @($ownerRights | Where-Object { ($_ -band $write) -ne 0 }).Count -eq 0)

    # The probe runs with a filtered token: it may modify its run folder and
    # only read the runner folder.
    $u = 'S-1-5-21-1-2-3-1001'
    $s = & $GuardMod { param($r, $s) New-JlsRunFolders -Root $r -Run 'split' -ProbeSid $s -ProbeElevated $false } $Safe $u
    Eq 'probe filtered: no problems' (@($s.Problems) -join '; ') ''
    Eq 'probe filtered: the user may modify the run folder' @(Grants $s.RunDir $u | Where-Object { ($_ -band 0x1301BF) -eq 0x1301BF }).Count 1
    $rg = @(Grants $s.RunnerDir $u)
    Ok 'probe filtered: the user may only read the runner folder' ($rg.Count -ge 1 -and @($rg | Where-Object { ($_ -band $write) -ne 0 }).Count -eq 0)
    Eq 'probe filtered: runner folder admins only' (Problems $s.RunnerDir) ''
    $s = & $GuardMod { param($r, $s) New-JlsRunFolders -Root $r -Run 'split' -ProbeSid $s -ProbeElevated $false } $Safe $u
    Eq 'probe filtered, folders again: still one grant' @(Grants $s.RunDir $u).Count 1

    # A run folder a user may change is no place for an elevated probe.
    $x = & $GuardMod { param($r, $s) New-JlsRunFolders -Root $r -Run 'split' -ProbeSid $s -ProbeElevated $true } $Safe $me
    Ok ('probe elevated, run folder a user may modify: refused [' + (@($x.Problems) -join '; ') + ']') (@($x.Problems | Where-Object { $_ -like ($s.RunDir + ': ' + $u + ' *') }).Count -ge 1)

    # A junction in place of the runner folder: refused, nothing changed
    # where it points.
    $target = Join-Path $Work 'junction-target'
    New-Item -ItemType Directory -Force -Path $target | Out-Null
    New-Item -ItemType Junction -Path (Join-Path $Safe 'junc-runner') -Target $target | Out-Null
    $threw = ''
    try { & $GuardMod { param($r, $s) New-JlsRunFolders -Root $r -Run 'junc' -ProbeSid $s -ProbeElevated $false } $Safe $u | Out-Null } catch { $threw = $_.Exception.Message }
    Ok ('junction as runner folder: refused [' + $threw + ']') ($threw -like '*junction or link*')
    Eq 'junction as runner folder: target not changed' @(Grants $target $u).Count 0

    # -Root itself, or a folder above it, a junction to an admin-only
    # folder: refused before anything is made or any permission changes,
    # also for an elevated probe's own output folders; no permission change
    # goes through such a junction either.
    $jRootT = Join-Path $Safe 'jroot-target'
    $jUpT = Join-Path $Safe 'jup-target'
    $jUpRootT = Join-Path $jUpT 'root'
    foreach ($d in @($jRootT, $jUpT, $jUpRootT)) { & $GuardMod { param($p) New-JlsAdminFolder -Path $p } $d }
    $jRoot = Join-Path $Safe 'jroot'
    $jUp = Join-Path $Safe 'jup'
    New-Item -ItemType Junction -Path $jRoot -Target $jRootT | Out-Null
    New-Item -ItemType Junction -Path $jUp -Target $jUpT | Out-Null
    function JSnap {
        $l = @(@($jRootT, $jUpT, $jUpRootT) | ForEach-Object { $_ + ' has ' + ((Get-ChildItem -LiteralPath $_ -Force -Name | Sort-Object) -join ',') })
        $l += @(@($jRootT, $jUpT, $jUpRootT, $jRoot, $jUp) | ForEach-Object { $_ + ' ' + (Get-Acl -LiteralPath $_).Sddl })
        return ($l -join "`n")
    }
    $jBefore = JSnap
    $script:JunctionRootRefused = $true
    foreach ($r in @($jRoot, (Join-Path $jUp 'root'))) {
        foreach ($pe in @($false, $true)) {
            $x = $null; $threw = ''
            try { $x = & $GuardMod { param($r, $s, $e) New-JlsRunFolders -Root $r -Run 'jr' -ProbeSid $s -ProbeElevated $e } $r $u $pe } catch { $threw = $_.Exception.Message }
            $why = $threw + (@($x.Problems) -join '; ')
            if ($why -notlike '*junction or link*') { $script:JunctionRootRefused = $false }
            Ok ('root ' + $r + ' (a junction at or above it), probe elevated ' + $pe + ': refused [' + $why + ']') ($why -like '*junction or link*')
        }
        $bad = @(& $GuardMod { param($r, $d) Initialize-JlsAdminOutput -Root $r -Dirs $d } $r @((Join-Path $r 'jo'), (Join-Path $r 'jo\task')))
        Ok ('elevated probe output under root ' + $r + ': refused [' + ($bad -join '; ') + ']') (($bad -join '; ') -like '*junction or link*')
    }
    $threw = ''
    try { & $GuardMod { param($p, $s) Add-JlsAce -Path $p -Sid $s -Rights 0x1200A9 } (Join-Path $jUp 'root') $u } catch { $threw = $_.Exception.Message }
    Ok ('new rule on a folder under a junction: refused [' + $threw + ']') ($threw -like '*junction or link*')
    $threw = ''
    try { & $GuardMod { param($p) Set-JlsAdminOwner -Path $p } $jRoot } catch { $threw = $_.Exception.Message }
    Ok ('owner change on a junction: refused [' + $threw + ']') ($threw -like '*junction or link*')
    Eq 'junction at or above -Root: nothing made where it points, no permission changed' (JSnap) $jBefore
    Eq 'junction at or above -Root: the user got no grant there' ((@($jRootT, $jUpT, $jUpRootT) | ForEach-Object { @(Grants $_ $u).Count }) -join ',') '0,0,0'

    # -Run must name one plain folder right under -Root that is not a
    # runner folder: a name that leaves the root, a device name, a name
    # Windows changes (trailing dot or space, 8.3 short name) or another
    # run's runner folder is refused before anything is made or any
    # permission changes.
    $nest = Join-Path $Safe 'nest'
    & $GuardMod { param($p) New-JlsAdminFolder -Path $p } $nest
    function Snap([string[]]$acls) {
        $l = @(@($Safe, $nest) | ForEach-Object { $_ + ' has ' + ((Get-ChildItem -LiteralPath $_ -Force -Name | Sort-Object) -join ',') })
        $l += @($acls | ForEach-Object { $_ + ' ' + (Get-Acl -LiteralPath $_).Sddl })
        return ($l -join "`n")
    }
    function Refused([string]$root, [string]$run) {
        $r = $null; $threw = ''
        try { $r = & $GuardMod { param($r, $n, $s) New-JlsRunFolders -Root $r -Run $n -ProbeSid $s -ProbeElevated $false } $root $run $u } catch { $threw = $_.Exception.Message }
        $why = ($threw + (@($r.Problems) -join '; '))
        Ok ('run [' + $run + '] under ' + $root + ': refused [' + $why + ']') ([bool]$why)
    }
    $acls = @($Safe, $nest, $s.RunDir, $s.RunnerDir, $f.RunDir, $f.RunnerDir)
    $before = Snap $acls
    foreach ($n in @('..\esc', 'a\b', 'C:\abs', 'CON', 'nul.txt', 'Com1', 'x.', 'x ')) { Refused $nest $n }
    # Another run's runner folder (any case), also by its short name.
    foreach ($n in @('split-runner', 'SPLIT-Runner', 'full-runner')) { Refused $Safe $n }
    $short = (New-Object -ComObject Scripting.FileSystemObject).GetFolder($s.RunnerDir).ShortName
    if ($short -and $short -ne (Split-Path -Leaf $s.RunnerDir)) { Refused $Safe $short } else { Write-Host 'no 8.3 short names here: short-name case skipped' }
    Eq 'bad run names: nothing made, no permission changed' (Snap $acls) $before
    Eq 'bad run names: the runner folder of run split still only readable by the user' @(Grants $s.RunnerDir $u | Where-Object { ($_ -band $write) -ne 0 }).Count 0

    # What is there already is checked before anything changes too: a
    # junction or a file in place of the run folder, a runner folder others
    # may change, a junction inside an old run folder (new permissions would
    # spread into it).
    $jt = Join-Path $Work 'run-junction-target'
    New-Item -ItemType Directory -Force -Path $jt | Out-Null
    New-Item -ItemType Junction -Path (Join-Path $nest 'jrun') -Target $jt | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $nest 'frun'), 'x')
    $wr = Join-Path $nest 'wr-runner'
    New-Item -ItemType Directory -Path $wr | Out-Null
    & icacls $wr /grant '*S-1-5-32-545:(OI)(CI)M' | Out-Null
    $inner = Join-Path $nest 'inner'
    New-Item -ItemType Directory -Path $inner | Out-Null
    New-Item -ItemType Junction -Path (Join-Path $inner 'png') -Target $jt | Out-Null
    $acls = @($Safe, $nest, $jt, $wr, $inner)
    $before = Snap $acls
    foreach ($n in @('jrun', 'frun', 'wr', 'inner')) { Refused $nest $n }
    Eq 'run folders with something wrong there already: nothing made, no permission changed' (Snap $acls) $before
    Eq 'junction as run folder: target not changed' @(Grants $jt $u).Count 0

    # Output folders of an elevated probe.
    $bad = @(& $GuardMod { param($r, $d) Initialize-JlsAdminOutput -Root $r -Dirs $d } $Safe @((Join-Path $Safe 'out'), (Join-Path $Safe 'out\task')))
    Eq 'elevated probe output in the admin-only root: made' (($bad -join '; ') + ' ' + (Test-Path -LiteralPath (Join-Path $Safe 'out\task'))) ' True'
    Eq 'elevated probe output: owner Administrators' (Owner (Join-Path $Safe 'out\task')) 'S-1-5-32-544'
    $bad = @(& $GuardMod { param($r, $d) Initialize-JlsAdminOutput -Root $r -Dirs $d } $Work @((Join-Path $Work 'elev-out')))
    Ok ('elevated probe output where others may write: refused [' + ($bad -join '; ') + ']') ($bad.Count -ge 1)
    Ok 'elevated probe output where others may write: nothing made' (-not (Test-Path -LiteralPath (Join-Path $Work 'elev-out')))
    $bad = @(& $GuardMod { param($r, $d) Initialize-JlsAdminOutput -Root $r -Dirs $d } $Safe @($s.RunDir, (Join-Path $s.RunDir 'task')))
    Ok ('elevated probe output in a run folder a user may modify: refused [' + ($bad -join '; ') + ']') ($bad.Count -ge 1)
    Ok 'elevated probe output in a run folder a user may modify: nothing made' (-not (Test-Path -LiteralPath (Join-Path $s.RunDir 'task')))

    # The probe's own files.
    $bin = Join-Path $Safe 'bin'
    $files = @(& $GuardMod { $JlsProbeFiles } | ForEach-Object { Join-Path $bin $_ })
    Ok ('probe files: ' + ((& $GuardMod { $JlsProbeFiles }) -join ' ')) ($files.Count -ge 5)
    Eq 'probe files in the admin-only bin: no problems' (@(& $GuardMod { param($f) Get-JlsPathProblems -Files $f } $files) -join '; ') ''
    $bad = @(& $GuardMod { param($f) Get-JlsPathProblems -Files $f } @($files + (Join-Path $bin 'none.json')))
    Ok ('a missing file is a problem [' + ($bad -join '; ') + ']') (@($bad | Where-Object { $_ -like '*none.json*' }).Count -eq 1)
    $file = Join-Path $Safe 'owned.txt'
    [System.IO.File]::WriteAllText($file, 'x')
    & $GuardMod { param($p) Set-JlsAdminOwner -Path $p } $file
    Eq 'a file the runner writes: owner Administrators' (Owner $file) 'S-1-5-32-544'
}

Section 'an old runner folder: links in it are refused, writes never go through one' {
    if (-not $Safe) { Write-Host 'skipped (not admin)'; return }
    $u = 'S-1-5-21-1-2-3-1001'
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    # Where the links point: a folder elsewhere on the same volume as the
    # admin-only layout (a hard link cannot cross volumes).
    $vt = Join-Path ([System.IO.Path]::GetTempPath()) ('jlsmooth-victim-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
    New-Item -ItemType Directory -Force -Path $vt | Out-Null
    $victim = Join-Path $vt 'victim.txt'
    [System.IO.File]::WriteAllText($victim, 'original')
    $sameVolume = [string]::Equals([System.IO.Path]::GetPathRoot($vt), [System.IO.Path]::GetPathRoot($Safe), [System.StringComparison]::OrdinalIgnoreCase)
    function Victim { return (((Get-ChildItem -LiteralPath $vt -Force -Name | Sort-Object) -join ',') + ' | ' + [System.IO.File]::ReadAllText($victim) + ' | ' + (Get-Acl -LiteralPath $vt).Sddl + ' | ' + (Get-Acl -LiteralPath $victim).Sddl) }

    # An old run; its runner folder keeps the rules it should have. Links
    # put there later: in place of the old fixed tmp file of the outage CSV
    # (a symbolic link and a hard link), of an end file, and a junction for
    # a subfolder.
    $f = & $GuardMod { param($r, $s) New-JlsRunFolders -Root $r -Run 'reuse' -ProbeSid $s -ProbeElevated $false } $Safe $u
    Eq 'old run: folders made' (@($f.Problems) -join '; ') ''
    $rd = $f.RunnerDir
    New-Item -ItemType SymbolicLink -Path (Join-Path $rd 'A-outage.csv.tmp') -Target $victim | Out-Null
    if ($sameVolume) { New-Item -ItemType HardLink -Path (Join-Path $rd 'B-outage.csv.tmp') -Target $victim | Out-Null }
    else { Write-Host ('no hard link: ' + $vt + ' is on another volume') }
    New-Item -ItemType SymbolicLink -Path (Join-Path $rd 'x.end') -Target $victim | Out-Null
    New-Item -ItemType Junction -Path (Join-Path $rd 'sub') -Target $vt | Out-Null
    $before = Victim
    $rdAcl = (Get-Acl -LiteralPath $rd).Sddl

    # Run folders again: the runner folder is checked for links even though
    # its rules are as expected.
    $again = & $GuardMod { param($r, $s) New-JlsRunFolders -Root $r -Run 'reuse' -ProbeSid $s -ProbeElevated $false } $Safe $u
    $p = @($again.Problems) -join '; '
    $hits = @(@('A-outage.csv.tmp', 'x.end', 'sub') | Where-Object { $p -like ('*' + (Join-Path $rd $_) + ': junction or link*') })
    $script:ReuseRefused = ($hits.Count -eq 3)
    foreach ($n in @('A-outage.csv.tmp', 'x.end', 'sub')) { Ok ('old runner folder with its rules, ' + $n + ' a link: refused [' + $p + ']') ($hits -contains $n) }
    Eq 'old runner folder with links: its permissions not changed' (Get-Acl -LiteralPath $rd).Sddl $rdAcl

    # Whole-file writes never go through a link: each write makes a new tmp
    # file of its own, only where nothing is there yet.
    $csvA = Join-Path $rd 'A-outage.csv'
    & $OutageMod { param($p) Write-JlsFile -Path $p -Text "n`n" } $csvA
    $csvB = Join-Path $rd 'B-outage.csv'
    & $OutageMod { param($p) Write-JlsFile -Path $p -Text "m`n" } $csvB
    Eq 'write where a link or hard link has the old tmp name: where it points not changed' (Victim) $before
    Eq 'write where a link has the old tmp name: the files written' ([System.IO.File]::ReadAllText($csvA) + [System.IO.File]::ReadAllText($csvB)) "n`nm`n"
    Ok 'write where a link has the old tmp name: plain files' (-not (& $GuardMod { param($p) Test-JlsReparse $p } $csvA) -and -not (& $GuardMod { param($p) Test-JlsReparse $p } $csvB))
    Eq 'write where a link has the old tmp name: no tmp file of its own left' @(Get-ChildItem -LiteralPath $rd -Force -Name | Where-Object { $_ -like '*.tmp' -and @('A-outage.csv.tmp', 'B-outage.csv.tmp') -notcontains $_ }).Count 0
    if ($sameVolume) {
        # A hard link in place of the file itself: the file is replaced,
        # its other name keeps the old content.
        $h = Join-Path $rd 'h.end'
        New-Item -ItemType HardLink -Path $h -Target $victim | Out-Null
        $hb = Victim
        & $OutageMod { param($p) Write-JlsFile -Path $p -Text 'new' } $h
        Eq 'write over a hard link: its other name not changed' (Victim) $hb
        Eq 'write over a hard link: the new content' ([System.IO.File]::ReadAllText($h)) 'new'
    }

    # With -Base (as the elevated runner writes): the file and its tmp file
    # are checked before each step; a link on the way is refused.
    function WriteRefused([string]$p) {
        $threw = ''
        try { & $OutageMod { param($p, $b, $o) Write-JlsFile -Path $p -Text 'code=0' -Base $b -Owner $o } $p $Safe $me } catch { $threw = $_.Exception.Message }
        Ok ('write to ' + $p + ' (a link, or under one): refused [' + $threw + ']') ($threw -like '*junction or link*')
    }
    WriteRefused (Join-Path $rd 'x.end')
    WriteRefused (Join-Path $rd 'sub\y.end')
    Eq 'refused writes: where the links point not changed' (Victim) $before

    # The outage set and the runner's end file, with -Base.
    $calls = New-Object 'System.Collections.Generic.List[string]'
    $fake = @{}
    $fake.AddRule = { param($Name, $Program, $Direction) $calls.Add('add ' + $Name) }.GetNewClosure()
    $fake.RemoveRule = { param($Name) $calls.Add('remove ' + $Name) }.GetNewClosure()
    $fake.ListRules = { }.GetNewClosure()
    $fake.DeadMan = { param($s) $calls.Add('deadman ' + $s); 'ok' }.GetNewClosure()
    $fake.UnregisterDeadMan = { }.GetNewClosure()
    New-Item -ItemType SymbolicLink -Path (Join-Path $rd 'C-outage.csv') -Target $victim | Out-Null
    $threw = ''
    try { & $OutageMod { param($b, $c, $r, $o) Invoke-JlsOutageSchedule -Backend $b -App 'jerislink' -Program 'C:\x\viewer.exe' -Durations @(0.05) -GapSeconds 0.1 -CsvPath $c -Base $r -Owner $o } $fake (Join-Path $rd 'C-outage.csv') $Safe $me | Out-Null } catch { $threw = $_.Exception.Message }
    Ok ('outage set, its CSV a link: refused [' + $threw + ']') ($threw -like '*junction or link*')
    Eq 'outage set, its CSV a link: no firewall call' ($calls -join ' | ') ''
    $calls.Clear()
    $csvD = Join-Path $rd 'D-outage.csv'
    $r = $null
    try { $r = & $OutageMod { param($b, $c, $r, $o) Invoke-JlsOutageSchedule -Backend $b -App 'jerislink' -Program 'C:\x\viewer.exe' -Durations @(0.05) -GapSeconds 0.1 -CsvPath $c -Base $r -Owner $o } $fake $csvD $Safe $me } catch { Write-Host ('threw: ' + $_.Exception.Message) }
    Eq 'outage set, a plain CSV under the admin-only root: code / done' $(if ($r) { '{0} {1}' -f $r.Code, $r.Done } else { 'threw' }) '0 1'
    Eq 'outage set, a plain CSV under the admin-only root: header and one row' $(if (Test-Path -LiteralPath $csvD) { @([System.IO.File]::ReadAllLines($csvD) | Where-Object { $_ }).Count } else { 0 }) 2
    # The ready file is the probe's: a plain file in a folder of its own
    # (not where the links point, which must stay as it was).
    $rdy = Join-Path ([System.IO.Path]::GetTempPath()) ('jlsmooth-ready-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
    New-Item -ItemType Directory -Force -Path $rdy | Out-Null
    $ready = Join-Path $rdy 'x.ready'
    [System.IO.File]::WriteAllText($ready, '{"app":"jerislink","session":3}')
    $threw = ''
    try { & $OutageMod { param($b, $rp, $e, $c, $r, $o) Invoke-JlsRunnerOutages -Backend $b -App 'jerislink' -SessionId 3 -ReadyPath $rp -EndPath $e -CsvPath $c -Durations @(0.05) -GapSeconds 0.1 -GetProgram { 'C:\x\viewer.exe' } -Base $r -Owner $o } $fake $ready (Join-Path $rd 'x.end') (Join-Path $rd 'E-outage.csv') $Safe $me | Out-Null } catch { $threw = $_.Exception.Message }
    Ok ('runner outage set, its end file a link: refused [' + $threw + ']') ($threw -like '*junction or link*')
    Eq 'refused outage writes: where the links point not changed' (Victim) $before

    # What the runner reads from the probe's run folder is data, and only
    # from a plain file: a ready file or a copy of the outage CSV that is a
    # link is refused, not read.
    $okReady = Join-Path $vt 'ok.ready'
    [System.IO.File]::WriteAllText($okReady, '{"app":"jerislink","session":3}')
    $lr = Join-Path $rd 'link.ready'
    New-Item -ItemType SymbolicLink -Path $lr -Target $okReady | Out-Null
    $why = [string](& $OutageMod { param($p) Test-JlsReady -Path $p -App 'jerislink' -SessionId 3 } $lr)
    Ok ('ready file a link: refused [' + $why + ']') ($why -like '*junction or link*')
    $why = [string](& $OutageMod { param($p) Test-JlsReady -Path $p -App 'jerislink' -SessionId 3 } (Join-Path $rd 'sub\ok.ready'))
    Ok ('ready file under a junction: refused [' + $why + ']') ($why -like '*junction or link*')
    $lc = Join-Path $rd 'copy-link.csv'
    New-Item -ItemType SymbolicLink -Path $lc -Target $csvD | Out-Null
    $why = [string](& $OutageMod { param($a, $b) Test-JlsOutageCopy -RunnerCsv $a -ProbeCsv $b } $csvD $lc)
    Ok ('copy of the outage CSV a link (same bytes): refused [' + $why + ']') ($why -like '*junction or link*')
}

Section 'the console-session helper compiles only in an admin-only folder' {
    if (-not $Safe) { Write-Host 'skipped (not admin)'; return }
    # Add-Type writes the C# source and the compiled DLL to %TMP% and loads
    # that DLL; the user's %TMP% is open to every program of the user. In a
    # new process (the type compiles once per process) with %TMP% pointing
    # nowhere: refused for a folder others may change, compiled in the
    # admin-only one, %TMP% and %TEMP% back as they were.
    $ok = Join-Path $Safe 'compile-tmp'
    & $GuardMod { param($p) New-JlsAdminFolder -Path $p } $ok
    $nowhere = Join-Path $Work 'no-such-tmp'
    $cmd = "`$ErrorActionPreference = 'Stop'; . '" + (Join-Path $Here 'jlsmooth-outage.ps1') + "'; `$env:TMP = '" + $nowhere + "'; `$env:TEMP = `$env:TMP; " +
        "`$r = ''; try { Get-JlsConsoleSession -TempDir '" + $Work + "' | Out-Null; `$r = 'ran' } catch { `$r = 'refused: ' + `$_.Exception.Message }; " +
        "'user-writable: ' + `$r + ' compiled=' + [bool]('JlsWts' -as [type]); " +
        "`$s = Get-JlsConsoleSession -TempDir '" + $ok + "'; 'admin-only: id=' + `$s.Id + ' restored=' + (`$env:TMP -eq '" + $nowhere + "' -and `$env:TEMP -eq '" + $nowhere + "')"
    $o = @(& $Ps -NoProfile -ExecutionPolicy Bypass -Command $cmd 2>&1 | ForEach-Object { [string]$_ })
    $t = $o -join ' | '
    Ok ('a folder others may change: refused, nothing compiled [' + $t + ']') (@($o | Where-Object { $_ -like ('user-writable: refused: *' + $Work + '*compiled=False') }).Count -eq 1)
    Ok ('the admin-only folder: compiled, %TMP% and %TEMP% restored [' + $t + ']') (@($o | Where-Object { $_ -like 'admin-only: id=* restored=True' }).Count -eq 1)
}

Section 'an old run folder is used again only when nobody else could have changed it' {
    if (-not $Safe) { Write-Host 'skipped (not admin)'; return }
    # New-JlsRunFolders checks an old run folder's owner and rules before it
    # looks at anything in it: a folder the user owns (or may change) could
    # change while it is scanned, before the owner and new rules are set.
    # Such a folder stops the run (owner) or is a problem (a rule), with
    # nothing made or changed.
    $sidType = [System.Security.Principal.SecurityIdentifier]
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $u = 'S-1-5-21-1-2-3-1001'
    $own = Join-Path $Safe 'own'
    & $GuardMod { param($p) New-JlsAdminFolder -Path $p } $own
    function Mine($p) { & icacls $p /setowner ('*' + $me) | Out-Null; if ($LASTEXITCODE -ne 0) { throw ('icacls /setowner on ' + $p + ' failed') } }
    function Snap { return (@(Get-ChildItem -LiteralPath $own -Force | Sort-Object Name | ForEach-Object { $_.Name + ' ' + (Get-Acl -LiteralPath $_.FullName).Sddl + ' [' + ((Get-ChildItem -LiteralPath $_.FullName -Force -Name | Sort-Object) -join ',') + ']' }) -join ' | ') }
    function Folders([string]$run, [string]$sid, [bool]$elev) {
        try { $f = & $GuardMod { param($r, $n, $s, $e) New-JlsRunFolders -Root $r -Run $n -ProbeSid $s -ProbeElevated $e } $own $run $sid $elev; return ('problems: ' + (@($f.Problems) -join '; ')) }
        catch { return ('threw: ' + $_.Exception.Message) }
    }

    # A runner folder the user made (owned by the user).
    $pa = Join-Path $own 'pa-runner'
    New-Item -ItemType Directory -Path $pa | Out-Null
    Mine $pa
    $before = Snap
    $r = Folders 'pa' $me $true
    Ok ('runner folder owned by the user: stops [' + $r + ']') ($r -like ('threw: *' + $pa + ' is owned by ' + $me + '*'))
    Eq 'runner folder owned by the user: nothing made or changed' (Snap) $before

    # The same with a junction in it: stops on the owner, before the
    # junction is looked at; nothing changed where it points.
    $vt = Join-Path $Work 'own-victim'
    New-Item -ItemType Directory -Force -Path $vt | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $vt 'v.txt'), 'original')
    $pe = Join-Path $own 'pe-runner'
    New-Item -ItemType Directory -Path $pe | Out-Null
    New-Item -ItemType Junction -Path (Join-Path $pe 'sub') -Target $vt | Out-Null
    Mine $pe
    $vb = ((Get-ChildItem -LiteralPath $vt -Force -Name | Sort-Object) -join ',') + ' ' + (Get-Acl -LiteralPath $vt).Sddl
    $before = Snap
    $r = Folders 'pe' $me $true
    Ok ('runner folder owned by the user, a junction in it: stops on the owner, not scanned [' + $r + ']') ($r -like ('threw: *' + $pe + ' is owned by *') -and $r -notlike '*junction or link*')
    Eq 'runner folder owned by the user, a junction in it: nothing made or changed' (Snap) $before
    Eq 'runner folder owned by the user, a junction in it: where it points not changed' (((Get-ChildItem -LiteralPath $vt -Force -Name | Sort-Object) -join ',') + ' ' + (Get-Acl -LiteralPath $vt).Sddl) $vb

    # A run folder of a filtered probe the runner made, its owner changed
    # since to the user (the account the probe runs as).
    Eq 'filtered probe: folders made' (Folders 'pb' $u $false) 'problems: '
    $pb = Join-Path $own 'pb'
    Mine $pb
    $before = Snap
    $r = Folders 'pb' $u $false
    Ok ('filtered probe, run folder now owned by the user: stops [' + $r + ']') ($r -like ('threw: *' + $pb + ' is owned by ' + $me + '*'))
    Eq 'filtered probe, run folder now owned by the user: nothing made or changed' (Snap) $before

    # The same for an elevated probe.
    Eq 'elevated probe: folders made' (Folders 'pd' $me $true) 'problems: '
    $pd = Join-Path $own 'pd'
    Mine $pd
    $before = Snap
    $r = Folders 'pd' $me $true
    Ok ('elevated probe, run folder now owned by the user: stops [' + $r + ']') ($r -like ('threw: *' + $pd + ' is owned by ' + $me + '*'))
    Eq 'elevated probe, run folder now owned by the user: nothing made or changed' (Snap) $before

    # A run folder of a filtered probe with a rule added since that lets
    # Users change it: a problem, nothing changed.
    Eq 'filtered probe, second run: folders made' (Folders 'pc' $u $false) 'problems: '
    $pc = Join-Path $own 'pc'
    & icacls $pc /grant '*S-1-5-32-545:(OI)(CI)M' | Out-Null
    $before = Snap
    $r = Folders 'pc' $u $false
    Ok ('filtered probe, run folder Users may change: a problem [' + $r + ']') ($r -like ('problems: *' + [System.IO.Path]::GetFullPath($pc) + ': S-1-5-32-545 *'))
    Eq 'filtered probe, run folder Users may change: nothing made or changed' (Snap) $before

    # Folders the runner made, used again: fine.
    Eq 'filtered probe, folders again' (Folders 'pb2' $u $false) 'problems: '
    Eq 'filtered probe, folders again: no problem' (Folders 'pb2' $u $false) 'problems: '
    Eq 'elevated probe, folders again' (Folders 'pd2' $me $true) 'problems: '
    Eq 'elevated probe, folders again: no problem' (Folders 'pd2' $me $true) 'problems: '

    # A new folder is owned by Administrators from the start.
    $nf = Join-Path $own 'made-admin'
    $r = [string](& $GuardMod { param($p) try { [JlsGuard.Native]::CreateAdminDir($p); 'made ' + (Get-Acl -LiteralPath $p).GetOwner([System.Security.Principal.SecurityIdentifier]).Value } catch { 'threw: ' + $_.Exception.Message } } $nf)
    Eq 'a new folder: owner Administrators from the start' $r 'made S-1-5-32-544'
}

Section 'new folders and compile files get no write access for others from the folder above' {
    if (-not $Safe) { Write-Host 'skipped (not admin)'; return }
    # A folder only admins can change, with a rule that applies only to what
    # is made in it (inherit only) and lets Users change that: every new
    # file or folder there would get it. Such a -Root or compile folder is
    # refused with nothing made, and every folder the tools make has its own
    # protected rules: nothing from the folder above applies to it.
    $sidType = [System.Security.Principal.SecurityIdentifier]
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $u = 'S-1-5-21-1-2-3-1001'
    $inh = Join-Path $Safe 'inh'
    & $GuardMod { param($p) New-JlsAdminFolder -Path $p } $inh
    & icacls $inh /grant '*S-1-5-32-545:(OI)(CI)(IO)M' | Out-Null
    if ($LASTEXITCODE -ne 0) { throw ('icacls on ' + $inh + ' failed') }
    # Rules that apply to a file or folder and let someone other than
    # SYSTEM, Administrators or the probe account ($u) change it.
    function Others-Write([string]$p) {
        $l = @((Get-Acl -LiteralPath $p).GetAccessRules($true, $true, $sidType) | Where-Object {
                $_.AccessControlType -eq 'Allow' -and (([int]$_.PropagationFlags -band 2) -eq 0) -and
                @('S-1-5-18', 'S-1-5-32-544', $u) -notcontains $_.IdentityReference.Value -and
                (([int]$_.FileSystemRights -band 0x500D0156) -ne 0) } | ForEach-Object { $_.IdentityReference.Value + ' ' + $_.FileSystemRights })
        return ($l -join ', ')
    }
    function Inh-Kids { return ((Get-ChildItem -LiteralPath $inh -Force -Name | Sort-Object) -join ',') }
    Eq 'set-up: Users may not change the folder itself' (Others-Write $inh) ''

    # The check every -Root and compile folder goes through.
    $r = (@(& $GuardMod { param($p) Get-JlsPathProblems -Dirs @($p) } $inh) -join '; ')
    Ok ('a folder whose new files and folders Users may change: a problem [' + $r + ']') ($r -like ('*' + $inh + ': S-1-5-32-545 *'))
    $r = (@(& $GuardMod { param($b, $p) Get-JlsBelowProblems -Base $b -Path $p -Kind file } $Safe (Join-Path $inh 'x.txt')) -join '; ')
    Ok ('a file the probe would make in it: a problem [' + $r + ']') ($r -like ('*' + $inh + ': S-1-5-32-545 *'))
    $co = Join-Path $Safe 'co'
    & $GuardMod { param($p) New-JlsAdminFolder -Path $p } $co
    & icacls $co /grant '*S-1-3-0:(OI)(CI)(IO)F' | Out-Null
    $r = (@(& $GuardMod { param($p) Get-JlsPathProblems -Dirs @($p) } $co) -join '; ')
    Ok ('a CREATOR OWNER rule for what is made in it: a problem [' + $r + ']') ($r -like ('*' + $co + ': S-1-3-0 *'))

    # The runner's run folders there (filtered and elevated probe), the
    # probe's output folders and a compile: refused, nothing made.
    foreach ($e in @($false, $true)) {
        $s = $(if ($e) { $me } else { $u })
        $r = ''
        try { $f = & $GuardMod { param($a, $b, $c) New-JlsRunFolders -Root $a -Run 'ih' -ProbeSid $b -ProbeElevated $c } $inh $s $e; $r = 'problems: ' + (@($f.Problems) -join '; ') }
        catch { $r = 'threw: ' + $_.Exception.Message }
        Ok ('run folders there, elevated probe ' + $e + ': refused [' + $r + ']') ($r -like ('problems: *' + $inh + ': S-1-5-32-545 *'))
        Eq ('run folders there, elevated probe ' + $e + ': nothing made') (Inh-Kids) ''
    }
    $r = (@(& $GuardMod { param($a) Initialize-JlsAdminOutput -Root $a -Dirs @((Join-Path $a 'png')) } $inh) -join '; ')
    Ok ('probe output folders there: refused [' + $r + ']') ($r -like ('*' + $inh + ': S-1-5-32-545 *'))
    Eq 'probe output folders there: nothing made' (Inh-Kids) ''
    $r = [string](& $GuardMod { param($d) try { Add-JlsCompiledType -Dir $d -TypeDefinition 'public static class JlsNeverCompiledC { }'; 'compiled' } catch { 'refused: ' + $_.Exception.Message } } $inh)
    Ok ('a compile there: refused [' + $r + ']') ($r -like ('refused: others can change ' + $inh + '*S-1-5-32-545*'))
    Ok 'a compile there: nothing compiled' (-not ('JlsNeverCompiledC' -as [type]))
    Eq 'a compile there: nothing left' (Inh-Kids) ''

    # Folders the tools make get their own protected rules, so nothing from
    # the folder above applies, also where nothing was checked first.
    $nd = Join-Path $inh 'made'
    & $GuardMod { param($p) New-JlsAdminFolder -Path $p } $nd
    $acl = Get-Acl -LiteralPath $nd
    Ok ('a new admin folder there: protected rules [' + $acl.Sddl + ']') $acl.AreAccessRulesProtected
    Eq 'a new admin folder there: nobody else may change it' (Others-Write $nd) ''
    $nf = Join-Path $nd 'f.txt'
    & $GuardMod { param($p, $b) Write-JlsFile -Path $p -Text 'x' -Base $b } $nf $nd
    Eq 'a file written in it: nobody else may change it' (Others-Write $nf) ''
    $b = ''
    $why = ''
    try { $b = [string](& $GuardMod { param($d) New-JlsBuildFolder -Dir $d } $inh) } catch { $why = $_.Exception.Message }
    Ok ('the compile folder there: made [' + $why + ']') ($b -and (Test-Path -LiteralPath $b -PathType Container))
    if ($b -and (Test-Path -LiteralPath $b)) {
        $acl = Get-Acl -LiteralPath $b
        Eq 'the compile folder: owner Administrators' $acl.GetOwner($sidType).Value 'S-1-5-32-544'
        Ok ('the compile folder: protected rules [' + $acl.Sddl + ']') $acl.AreAccessRulesProtected
        Eq 'the compile folder: nobody else may change it' (Others-Write $b) ''
        Eq 'the compile folder: the same rules as a folder CreateAdminDir makes' $acl.GetSecurityDescriptorSddlForm('Access') ((Get-Acl -LiteralPath $nd).GetSecurityDescriptorSddlForm('Access'))
        $bf = Join-Path $b 'x.cs'
        [System.IO.File]::WriteAllText($bf, 'x')
        Eq 'a compile file in it: nobody else may change it' (Others-Write $bf) ''
    }

    # The same in an admin-only root: run folders, probe output folders.
    $okr = Join-Path $Safe 'okroot'
    & $GuardMod { param($p) New-JlsAdminFolder -Path $p } $okr
    # Only admins may read it (an admin may restrict -Root so): nothing made
    # in it may let others read it, the probe account aside, which gets only
    # its own rules.
    & icacls $okr /remove:g '*S-1-5-32-545' | Out-Null
    if ($LASTEXITCODE -ne 0) { throw ('icacls on ' + $okr + ' failed') }
    # Rules that let someone other than SYSTEM, Administrators, OWNER RIGHTS
    # or the SIDs in $ok read a file or folder, or what is made in it later
    # (inherit only); with -Here only the rules that apply to it.
    function Others-Read([string]$p, [string[]]$ok = @(), [switch]$Here) {
        $l = @((Get-Acl -LiteralPath $p).GetAccessRules($true, $true, $sidType) | Where-Object {
                $_.AccessControlType -eq 'Allow' -and (-not $Here -or (([int]$_.PropagationFlags -band 2) -eq 0)) -and
                (@('S-1-5-18', 'S-1-5-32-544', 'S-1-3-4') + $ok) -notcontains $_.IdentityReference.Value -and
                (([int]$_.FileSystemRights -band 0x90000001) -ne 0) } | ForEach-Object { $_.IdentityReference.Value + ' ' + $_.FileSystemRights })
        return ($l -join ', ')
    }
    # The rights one SID gets on a file or folder, as hex.
    function Rights([string]$p, [string]$sid) {
        return ((@((Get-Acl -LiteralPath $p).GetAccessRules($true, $true, $sidType) | Where-Object {
                        $_.AccessControlType -eq 'Allow' -and (([int]$_.PropagationFlags -band 2) -eq 0) -and $_.IdentityReference.Value -eq $sid } |
                    ForEach-Object { '0x' + ([int]$_.FileSystemRights).ToString('X') }) | Sort-Object -Unique) -join ',')
    }
    Eq 'set-up: only admins may read the admin-only root' (Others-Read $okr) ''
    # A compile there: its files go to a folder of their own, removed after.
    $r = [string](& $GuardMod { param($d) try { Add-JlsCompiledType -Dir $d -TypeDefinition 'public static class JlsCompiledInRoot { public static int N = 1; }'; 'compiled' } catch { 'refused: ' + $_.Exception.Message } } $okr)
    Eq 'a compile in an admin-only root: compiled' $r 'compiled'
    Eq 'a compile in an admin-only root: nothing left there' ((Get-ChildItem -LiteralPath $okr -Force -Name | Sort-Object) -join ',') ''
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'ok' -ProbeSid $b -ProbeElevated $false } $okr $u
    Eq 'filtered probe, run folders: no problem' (@($f.Problems) -join '; ') ''
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'oke' -ProbeSid $b -ProbeElevated $true } $okr $me
    Eq 'elevated probe, run folders: no problem' (@($f.Problems) -join '; ') ''
    $png = Join-Path $okr 'oke\png'
    Eq 'elevated probe, output folder: no problem' (@(& $GuardMod { param($a, $d) Initialize-JlsAdminOutput -Root $a -Dirs @($d) } $okr $png) -join '; ') ''
    foreach ($d in @('ok-runner', 'ok', 'oke-runner', 'oke', 'oke\png')) {
        $p = Join-Path $okr $d
        $acl = Get-Acl -LiteralPath $p
        Ok ($d + ': protected rules [' + $acl.Sddl + ']') $acl.AreAccessRulesProtected
        Eq ($d + ': nobody else may change it') (Others-Write $p) ''
    }

    # Nobody but admins and the probe account may read what is made in the
    # admin-only root: the run and runner folders, the probe's output
    # folders (calib-edge as the elevated probe makes it, and as a filtered
    # probe makes it: a plain folder in its run folder), a file Write-JlsFile
    # writes and a new file next to it (its tmp file is one), a compile
    # folder and a file in it.
    $edge = Join-Path $okr 'oke\calib-edge'
    Eq 'elevated probe, calib-edge folder: no problem' (@(& $GuardMod { param($a, $d) Initialize-JlsAdminOutput -Root $a -Dirs @($d) } $okr $edge) -join '; ') ''
    New-Item -ItemType Directory -Path (Join-Path $okr 'ok\calib-edge') | Out-Null
    & $GuardMod { param($p, $b) Write-JlsFile -Path $p -Text 'x' -Base $b } (Join-Path $png 'w.txt') $png
    $tf = Join-Path $png ('w.txt.' + [guid]::NewGuid().ToString('N') + '.tmp')
    [System.IO.File]::Open($tf, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None).Dispose()
    $probe = @{ 'ok-runner' = $u; 'ok' = $u; 'ok\calib-edge' = $u; 'oke-runner' = $me }
    foreach ($d in @('ok-runner', 'ok', 'ok\calib-edge', 'oke-runner', 'oke', 'oke\png', 'oke\calib-edge', 'oke\png\w.txt')) {
        $ok = @()
        if ($probe.ContainsKey($d)) { $ok = @($probe[$d]) }
        Eq ($d + ': nobody else may read it') (Others-Read (Join-Path $okr $d) $ok) ''
    }
    Eq 'a new file next to it (as the tmp file of Write-JlsFile): nobody else may read it' (Others-Read $tf) ''
    $b = [string](& $GuardMod { param($d) New-JlsBuildFolder -Dir $d } $okr)
    $bf = Join-Path $b 'x.cs'
    [System.IO.File]::WriteAllText($bf, 'x')
    Eq 'a compile folder there: nobody else may read it' (Others-Read $b) ''
    Eq 'a compile file in it: nobody else may read it' (Others-Read $bf) ''
    Remove-Item -LiteralPath $b -Recurse -Force
    # The probe account: exactly the rules it needs.
    Eq 'filtered probe: Modify on its run folder' (Rights (Join-Path $okr 'ok') $u) '0x1301BF'
    Eq 'filtered probe: Modify on calib-edge in it' (Rights (Join-Path $okr 'ok\calib-edge') $u) '0x1301BF'
    Eq 'filtered probe: read on its runner folder' (Rights (Join-Path $okr 'ok-runner') $u) '0x1200A9'
    Eq 'elevated probe: read on its runner folder' (Rights (Join-Path $okr 'oke-runner') $me) '0x1200A9'
    Eq 'elevated probe: no rule on its run folder' (Rights (Join-Path $okr 'oke') $me) ''
    Eq 'elevated probe: no rule on its output folder' (Rights $png $me) ''

    # An old run whose folders others may read (an older version gave Users
    # read): a problem, nothing changed.
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'old' -ProbeSid $b -ProbeElevated $false } $okr $u
    Eq 'old run: folders made' (@($f.Problems) -join '; ') ''
    $od = [System.IO.Path]::GetFullPath((Join-Path $okr 'old'))
    $odr = [System.IO.Path]::GetFullPath((Join-Path $okr 'old-runner'))
    & icacls $od /grant '*S-1-5-32-545:(OI)(CI)RX' | Out-Null
    & icacls $odr /grant '*S-1-5-11:(OI)(CI)RX' | Out-Null
    $before = (Get-Acl -LiteralPath $od).Sddl + ' ' + (Get-Acl -LiteralPath $odr).Sddl
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'old' -ProbeSid $b -ProbeElevated $false } $okr $u
    $r = @($f.Problems) -join '; '
    Ok ('old run folder Users may read: a problem [' + $r + ']') ($r -like ('*' + $od + ': S-1-5-32-545 *'))
    Ok ('old runner folder Authenticated Users may read: a problem [' + $r + ']') ($r -like ('*' + $odr + ': S-1-5-11 *'))
    Eq 'old run folders others may read: nothing changed' ((Get-Acl -LiteralPath $od).Sddl + ' ' + (Get-Acl -LiteralPath $odr).Sddl) $before

    # Rules that spread into what is made in a folder count as read too
    # (inherit only, also CREATOR OWNER): a folder can pass a check of its
    # own rules while every new file in it would get one.
    $ur = Join-Path $okr 'ur'
    & $GuardMod { param($p) New-JlsAdminFolder -Path $p } $ur
    & icacls $ur /grant '*S-1-5-32-545:(OI)(CI)(IO)RX' '*S-1-3-0:(OI)(IO)R' | Out-Null
    if ($LASTEXITCODE -ne 0) { throw ('icacls on ' + $ur + ' failed') }
    $r = (@(& $GuardMod { param($p) Get-JlsReadProblems -Path $p } ([System.IO.Path]::GetFullPath($ur))) -join '; ')
    Ok ('Users read on what is made in a folder: a problem [' + $r + ']') ($r -like '*: S-1-5-32-545 * on what is made in it*')
    Ok ('CREATOR OWNER read on what is made in a folder: a problem [' + $r + ']') ($r -like '*: S-1-3-0 * on what is made in it*')
    $r = (@(& $GuardMod { param($p, $s) Get-JlsReadProblems -Path $p -Allow @($s) } ([System.IO.Path]::GetFullPath((Join-Path $okr 'ok'))) $u) -join '; ')
    Eq 'run folder as made, the probe account allowed: no problem' $r ''

    # An old run whose folders pass a check of their own rules, but whose
    # inherit-only rules would let Users read every new file the runner or
    # the probe makes there: a problem, nothing changed.
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'oio' -ProbeSid $b -ProbeElevated $false } $okr $u
    Eq 'old run (inherit only): folders made' (@($f.Problems) -join '; ') ''
    $io = [System.IO.Path]::GetFullPath((Join-Path $okr 'oio'))
    $ior = [System.IO.Path]::GetFullPath((Join-Path $okr 'oio-runner'))
    & icacls $io /grant '*S-1-5-32-545:(OI)(CI)(IO)RX' | Out-Null
    & icacls $ior /grant '*S-1-5-32-545:(OI)(IO)R' | Out-Null
    Eq 'set-up: the old folders themselves give Users no read' ((Others-Read $io @($u) -Here) + (Others-Read $ior @($u) -Here)) ''
    $before = (Get-Acl -LiteralPath $io).Sddl + ' ' + (Get-Acl -LiteralPath $ior).Sddl
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'oio' -ProbeSid $b -ProbeElevated $false } $okr $u
    $r = @($f.Problems) -join '; '
    Ok ('old run folder, Users read on what is made in it: a problem [' + $r + ']') ($r -like ('*' + $io + ': S-1-5-32-545 * on what is made in it*'))
    Ok ('old runner folder, Users read on what is made in it: a problem [' + $r + ']') ($r -like ('*' + $ior + ': S-1-5-32-545 * on what is made in it*'))
    Eq 'old run folders, Users read on what is made in them: nothing changed' ((Get-Acl -LiteralPath $io).Sddl + ' ' + (Get-Acl -LiteralPath $ior).Sddl) $before

    # An old run whose folders are as made, but with things in them others
    # may read: a folder whose rules spread read to what is made in it, a
    # file, and a file in the runner folder. Each is a problem.
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'oin' -ProbeSid $b -ProbeElevated $false } $okr $u
    Eq 'old run (inside): folders made' (@($f.Problems) -join '; ') ''
    $in = [System.IO.Path]::GetFullPath((Join-Path $okr 'oin'))
    $inr = [System.IO.Path]::GetFullPath((Join-Path $okr 'oin-runner'))
    $ipng = Join-Path $in 'png'
    New-Item -ItemType Directory -Path $ipng | Out-Null
    & icacls $ipng /grant '*S-1-5-32-545:(OI)(CI)(IO)RX' | Out-Null
    $icsv = Join-Path $in 'sub\A-x.csv'
    New-Item -ItemType Directory -Path (Join-Path $in 'sub') | Out-Null
    [System.IO.File]::WriteAllText($icsv, 'x')
    & icacls $icsv /grant '*S-1-5-32-545:R' | Out-Null
    $ijs = Join-Path $inr 'old.json'
    [System.IO.File]::WriteAllText($ijs, 'x')
    & icacls $ijs /grant '*S-1-5-11:R' | Out-Null
    $before = (@($in, $inr, $ipng, $icsv, $ijs) | ForEach-Object { (Get-Acl -LiteralPath $_).Sddl }) -join ' '
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'oin' -ProbeSid $b -ProbeElevated $false } $okr $u
    $r = @($f.Problems) -join '; '
    Ok ('old run, a folder in it with Users read on what is made in it: a problem [' + $r + ']') ($r -like ('*' + $ipng + ': S-1-5-32-545 * on what is made in it*'))
    Ok ('old run, a file in a folder in it Users may read: a problem [' + $r + ']') ($r -like ('*' + $icsv + ': S-1-5-32-545 *'))
    Ok ('old runner folder, a file in it Authenticated Users may read: a problem [' + $r + ']') ($r -like ('*' + $ijs + ': S-1-5-11 *'))
    Eq 'old run, things in it others may read: nothing changed' ((@($in, $inr, $ipng, $icsv, $ijs) | ForEach-Object { (Get-Acl -LiteralPath $_).Sddl }) -join ' ') $before

    # An elevated probe run directly (not through the runner) on old output
    # folders: the run folder with an inherit-only Users read rule; an old
    # run with a png folder and a file others may read in it; a log file
    # Users may read; a log in a folder whose rules let Users read what is
    # made in it. Each is a problem, nothing made.
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'pe1' -ProbeSid $b -ProbeElevated $true } $okr $me
    $pe1 = [System.IO.Path]::GetFullPath($f.RunDir)
    & icacls $pe1 /grant '*S-1-5-32-545:(OI)(CI)(IO)RX' | Out-Null
    $r = (@(& $GuardMod { param($a, $d, $o) Initialize-JlsAdminOutput -Root $a -Dirs @($d, (Join-Path $d 'task')) -RunDir $d -Owner $o } $okr $pe1 $me) -join '; ')
    Ok ('elevated probe, old run folder with Users read on what is made in it: a problem [' + $r + ']') ($r -like ('*' + $pe1 + ': S-1-5-32-545 * on what is made in it*'))
    Ok 'elevated probe, old run folder with Users read on what is made in it: nothing made' (-not (Test-Path -LiteralPath (Join-Path $pe1 'task')))
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'pe2' -ProbeSid $b -ProbeElevated $true } $okr $me
    $pe2 = [System.IO.Path]::GetFullPath($f.RunDir)
    $p2png = Join-Path $pe2 'png'
    New-Item -ItemType Directory -Path (Join-Path $p2png 'old') | Out-Null
    & icacls (Join-Path $p2png 'old') /grant '*S-1-5-32-545:(OI)(IO)R' | Out-Null
    $p2f = Join-Path $p2png 'calib-still-001.png'
    [System.IO.File]::WriteAllText($p2f, 'x')
    & icacls $p2f /grant '*S-1-5-32-545:R' | Out-Null
    $lg = Join-Path $pe2 'probe.log'
    [System.IO.File]::WriteAllText($lg, 'x')
    & icacls $lg /grant '*S-1-5-11:R' | Out-Null
    $r = (@(& $GuardMod { param($a, $d, $l, $o) Initialize-JlsAdminOutput -Root $a -Dirs @($d, (Join-Path $d 'task')) -Files @($l) -RunDir $d -Owner $o } $okr $pe2 $lg $me) -join '; ')
    Ok ('elevated probe, old run, a folder deep in it with Users read on what is made in it: a problem [' + $r + ']') ($r -like ('*' + (Join-Path $p2png 'old') + ': S-1-5-32-545 * on what is made in it*'))
    Ok ('elevated probe, old run, a png in it Users may read: a problem [' + $r + ']') ($r -like ('*' + $p2f + ': S-1-5-32-545 *'))
    Ok ('elevated probe, old log file Authenticated Users may read: a problem [' + $r + ']') ($r -like ('*' + $lg + ': S-1-5-11 *'))
    Ok 'elevated probe, old run with things others may read: nothing made' (-not (Test-Path -LiteralPath (Join-Path $pe2 'task')))
    $r = (@(& $GuardMod { param($a, $l) Initialize-JlsAdminOutput -Root $a -Dirs @($a) -Files @($l) } $Safe (Join-Path $Safe 'pe3.log')) -join '; ')
    Ok ('elevated probe, log in a root that lets Users read what is made in it: a problem [' + $r + ']') ($r -like ('*' + [System.IO.Path]::GetFullPath($Safe) + ': S-1-5-32-545 *'))
    Ok 'elevated probe, log in a root Users may read: no log made' (-not (Test-Path -LiteralPath (Join-Path $Safe 'pe3.log')))

    # Old Edge profiles (calib-edge\<time>-<hex>): the probe never writes
    # there again (each calibration starts a new one) and Edge sets the rules
    # of what it writes there, so what is in them does not stop a run;
    # calib-edge itself (what a new profile folder gets from it) does.
    $en = [string](& $GuardMod { $JlsEdgeProfiles })
    Ok ('the Edge profile folder is the one jlsmooth.ps1 uses [' + $en + ']') ([System.IO.File]::ReadAllText((Join-Path $Here 'jlsmooth.ps1')).Contains("(Join-Path `$OutDir '" + $en + "')"))
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'oed' -ProbeSid $b -ProbeElevated $false } $okr $u
    $ce = [System.IO.Path]::GetFullPath((Join-Path $okr ('oed\' + $en)))
    $prof = Join-Path $ce '20261216-000000-abcdef\Network'
    New-Item -ItemType Directory -Path $prof | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $prof 'Cookies'), 'x')
    & icacls (Join-Path $prof 'Cookies') /grant '*S-1-15-2-1:R' | Out-Null
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'oed' -ProbeSid $b -ProbeElevated $false } $okr $u
    Eq 'old run, what Edge left in an old profile: no problem' (@($f.Problems) -join '; ') ''
    & icacls $ce /grant '*S-1-5-32-545:(OI)(CI)(IO)RX' | Out-Null
    $f = & $GuardMod { param($a, $b) New-JlsRunFolders -Root $a -Run 'oed' -ProbeSid $b -ProbeElevated $false } $okr $u
    $r = @($f.Problems) -join '; '
    Ok ('old run, calib-edge with Users read on what is made in it: a problem [' + $r + ']') ($r -like ('*' + $ce + ': S-1-5-32-545 * on what is made in it*'))
}

Section 'the elevated runner reads a probe file through one checked handle' {
    if (-not $Safe) { Write-Host 'skipped (not admin)'; return }
    # Read-JlsDataFile: every folder below -Base and the file are opened by
    # name relative to the folder above, a junction or link is refused, not
    # followed, and the bytes come from the handle that was checked; no
    # check by path and then a read by path, which a probe that may change
    # its run folder could swap in between.
    $hr = Join-Path $Work 'hread'
    $vt = Join-Path $Work 'hread-victim'
    New-Item -ItemType Directory -Force -Path (Join-Path $hr 'task') | Out-Null
    New-Item -ItemType Directory -Force -Path $vt | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $vt 'secret.txt'), 'secret')
    [System.IO.File]::WriteAllText((Join-Path $hr 'plain.txt'), 'plain text')
    [System.IO.File]::WriteAllText((Join-Path $hr 'task\deep.txt'), 'deep')
    function Read-Probe([string]$p, [string]$b, [int]$m = 1024) {
        return [string](& $OutageMod { param($p, $b, $m) try { $x = Read-JlsDataFile -Path $p -Base $b -MaxBytes $m; 'read ' + [System.Text.Encoding]::UTF8.GetString([byte[]]$x) } catch { 'threw ' + $_.Exception.GetType().Name + ': ' + $_.Exception.Message } } $p $b $m)
    }
    Eq 'a plain file' (Read-Probe (Join-Path $hr 'plain.txt') $hr) 'read plain text'
    Eq 'a plain file two folders down' (Read-Probe (Join-Path $hr 'task\deep.txt') $hr) 'read deep'
    $r = Read-Probe (Join-Path $hr 'plain.txt') $hr 4
    Ok ('over the size cap: refused [' + $r + ']') ($r -like 'threw *over 4 bytes*')
    $r = Read-Probe (Join-Path $hr 'none.txt') $hr
    Ok ('missing: FileNotFoundException [' + $r + ']') ($r -like 'threw FileNotFoundException:*missing*')
    New-Item -ItemType SymbolicLink -Path (Join-Path $hr 'link.txt') -Target (Join-Path $vt 'secret.txt') | Out-Null
    $r = Read-Probe (Join-Path $hr 'link.txt') $hr
    Ok ('a file link: refused, not followed [' + $r + ']') ($r -like 'threw *junction or link*')
    New-Item -ItemType Junction -Path (Join-Path $hr 'j') -Target $vt | Out-Null
    $r = Read-Probe (Join-Path $hr 'j\secret.txt') $hr
    Ok ('a junction below the base: refused, not followed [' + $r + ']') ($r -like 'threw *junction or link*')
    $r = Read-Probe (Join-Path $hr 'j\secret.txt') (Join-Path $hr 'j')
    Ok ('the base a junction: refused [' + $r + ']') ($r -like 'threw *junction or link*')
    [System.IO.File]::WriteAllText((Join-Path $hr 'two.txt'), 'two')
    New-Item -ItemType HardLink -Path (Join-Path $hr 'two-b.txt') -Target (Join-Path $hr 'two.txt') | Out-Null
    $r = Read-Probe (Join-Path $hr 'two.txt') $hr
    Ok ('a file with another name (hard link): refused [' + $r + ']') ($r -like 'threw *hard link*')
    $r = Read-Probe (Join-Path $hr 'task') $hr
    Ok ('a folder: refused [' + $r + ']') ($r -like 'threw *a folder, not a file*')
    $r = Read-Probe (Join-Path $vt 'secret.txt') $hr
    Ok ('outside the base: refused [' + $r + ']') ($r -like 'threw *not under*')
    # The probe may still be writing its log: read what is there.
    $open = Join-Path $hr 'open.log'
    $w = New-Object System.IO.FileStream($open, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::Read)
    try {
        $t = [System.Text.Encoding]::ASCII.GetBytes('line 1')
        $w.Write($t, 0, $t.Length); $w.Flush()
        Eq 'a file the probe still writes' (Read-Probe $open $hr) 'read line 1'
    }
    finally { $w.Dispose() }

    # Swapped between the check and the read: Get-JlsReparseOnPath (the
    # check by path) swaps a folder or file for a link right after it ran,
    # as a probe that may change its run folder could. Read by path after
    # the check, the read would follow the link.
    & $OutageMod {
        $script:JlsRealReparse = ${function:Get-JlsReparseOnPath}
        Set-Item function:script:Get-JlsReparseOnPath {
            param([Parameter(Mandatory = $true)][string]$Path)
            $r = @(& $script:JlsRealReparse -Path $Path)
            if ($script:JlsSwap -and $Path -like $script:JlsSwapWhen) { $s = $script:JlsSwap; $script:JlsSwap = $null; & $s }
            return $r
        }
    }
    try {
        # The ready file: its folder swapped for a junction to one that
        # names the expected app and session.
        $rr = Join-Path $Work 'race-ready'
        $rs = Join-Path $Work 'race-ready-secret'
        New-Item -ItemType Directory -Force -Path (Join-Path $rr 'task') | Out-Null
        New-Item -ItemType Directory -Force -Path $rs | Out-Null
        [System.IO.File]::WriteAllText((Join-Path $rr 'task\x.ready'), '{"app":"parsec","session":3}')
        [System.IO.File]::WriteAllText((Join-Path $rs 'x.ready'), '{"app":"jerislink","session":3}')
        $swap = { Rename-Item -LiteralPath (Join-Path $rr 'task') -NewName 'task-old'; New-Item -ItemType Junction -Path (Join-Path $rr 'task') -Target $rs | Out-Null }.GetNewClosure()
        & $OutageMod { param($s, $w) $script:JlsSwap = $s; $script:JlsSwapWhen = $w } $swap '*'
        $why = [string](& $OutageMod { param($p) Test-JlsReady -Path $p -App 'jerislink' -SessionId 3 } (Join-Path $rr 'task\x.ready'))
        Ok ('ready file, its folder swapped for a junction after the check: refused [' + $why + ']') ($why -like '*junction or link*')
        Ok 'ready file race: the swap ran' (Test-Path -LiteralPath (Join-Path $rr 'task-old'))

        # The probe's copy of the outage CSV: swapped for a link to a file
        # with the runner's bytes.
        $cr = Join-Path $Work 'race-csv-runner'
        $cp = Join-Path $Work 'race-csv-probe'
        $co = Join-Path $Work 'race-csv-other'
        foreach ($d in @($cr, $cp, $co)) { New-Item -ItemType Directory -Force -Path $d | Out-Null }
        [System.IO.File]::WriteAllText((Join-Path $cr 'x.csv'), "a,b`n1,2`n")
        [System.IO.File]::WriteAllText((Join-Path $cp 'x.csv'), "a,b`n9,9`n")
        [System.IO.File]::WriteAllText((Join-Path $co 'same.csv'), "a,b`n1,2`n")
        $swap = { Remove-Item -LiteralPath (Join-Path $cp 'x.csv'); New-Item -ItemType SymbolicLink -Path (Join-Path $cp 'x.csv') -Target (Join-Path $co 'same.csv') | Out-Null }.GetNewClosure()
        & $OutageMod { param($s, $w) $script:JlsSwap = $s; $script:JlsSwapWhen = $w } $swap ($cp + '*')
        $why = [string](& $OutageMod { param($a, $b) Test-JlsOutageCopy -RunnerCsv $a -ProbeCsv $b } (Join-Path $cr 'x.csv') (Join-Path $cp 'x.csv'))
        Ok ('copy of the outage CSV swapped for a link after the check: refused [' + $why + ']') ($why -like '*junction or link*')
        Ok 'outage CSV race: the swap ran' ((Get-Item -LiteralPath (Join-Path $cp 'x.csv') -Force).Attributes.ToString() -match 'ReparsePoint')

        # With -Base: a folder below it swapped for a junction.
        $rb = Join-Path $Work 'race-base'
        $rbs = Join-Path $Work 'race-base-secret'
        New-Item -ItemType Directory -Force -Path (Join-Path $rb 'sub') | Out-Null
        New-Item -ItemType Directory -Force -Path $rbs | Out-Null
        [System.IO.File]::WriteAllText((Join-Path $rb 'sub\f.txt'), 'mine')
        [System.IO.File]::WriteAllText((Join-Path $rbs 'f.txt'), 'secret')
        $swap = { Rename-Item -LiteralPath (Join-Path $rb 'sub') -NewName 'sub-old'; New-Item -ItemType Junction -Path (Join-Path $rb 'sub') -Target $rbs | Out-Null }.GetNewClosure()
        & $OutageMod { param($s, $w) $script:JlsSwap = $s; $script:JlsSwapWhen = $w } $swap '*'
        $r = Read-Probe (Join-Path $rb 'sub\f.txt') $rb
        Ok ('-Base given, a folder below it swapped for a junction after the check: refused [' + $r + ']') ($r -like 'threw *junction or link*')
    }
    finally {
        & $OutageMod { Set-Item function:script:Get-JlsReparseOnPath $script:JlsRealReparse; $script:JlsSwap = $null }
    }
}

Section 'an elevated probe loads modules and compiles only from admin-only folders' {
    # Modules: the first thing the probe does is pin PSModulePath to the
    # system module folder (read as code, nothing runs).
    $tk = $null; $pe = $null
    $ast = [System.Management.Automation.Language.Parser]::ParseFile((Join-Path $Here 'jlsmooth.ps1'), [ref]$tk, [ref]$pe)
    Eq 'probe: first statement pins PSModulePath' $ast.EndBlock.Statements[0].Extent.Text '$env:PSModulePath = [System.IO.Path]::Combine($PSHOME, ''Modules'')'
    if (-not $Safe) { Write-Host 'the rest skipped (not admin)'; return }
    $bin = Join-Path $Safe 'bin'

    # Elevated, a module put in a folder on PSModulePath (the user's own
    # Documents folder is one) is not loaded, here for Get-Acl, which the
    # probe's first check uses.
    $mods = Join-Path $Work 'planted-probe-modules'
    $canary = Join-Path $Work 'planted-probe-canary.txt'
    New-Item -ItemType Directory -Force -Path (Join-Path $mods 'JlsPlantedProbe') | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $mods 'JlsPlantedProbe\JlsPlantedProbe.psm1'), ("function Get-Acl { [System.IO.File]::WriteAllText('" + $canary + "', 'loaded'); throw 'planted module' }`r`nExport-ModuleMember -Function Get-Acl`r`n"))
    $cmd = "`$env:PSModulePath = '" + $mods + ";' + `$env:PSModulePath; & '" + (Join-Path $bin 'jlsmooth.ps1') + "' -Mode selftest -Root '" + $Work + "' -Run planted-probe; exit `$LASTEXITCODE"
    $o = @(& { $ErrorActionPreference = 'Continue'; & $Ps -NoProfile -ExecutionPolicy Bypass -Command $cmd 2>&1 } | ForEach-Object { [string]$_ })
    Eq 'probe, a module put on PSModulePath: exit (the root others may change)' $LASTEXITCODE 4
    Ok ('probe, a module put on PSModulePath: not loaded [' + ($o -join ' | ') + ']') (-not (Test-Path -LiteralPath $canary))

    # JlSmooth.cs compiles in -Root (admin-only), not in %TMP%: with %TMP%
    # and %TEMP% pointing nowhere, the probe still compiles, then stops
    # where outage mode without the runner stops.
    $nowhere = Join-Path $Work 'no-such-tmp-probe'
    $log = Join-Path $Safe 'compile-probe\probe.log'
    $cmd = "`$env:TMP = '" + $nowhere + "'; `$env:TEMP = `$env:TMP; & '" + (Join-Path $bin 'jlsmooth.ps1') + "' -Mode outage -App jerislink -Root '" + $Safe + "' -Run compile-probe -LogFile '" + $log + "'; exit `$LASTEXITCODE"
    $o = @(& { $ErrorActionPreference = 'Continue'; & $Ps -NoProfile -ExecutionPolicy Bypass -Command $cmd 2>&1 } | ForEach-Object { [string]$_ })
    Eq 'probe, %TMP% nowhere: exit' $LASTEXITCODE 2
    $text = $(if (Test-Path -LiteralPath $log) { [System.IO.File]::ReadAllText($log) } else { '' })
    Ok 'probe, %TMP% nowhere: compiled in -Root, then outage mode refused' ($text -match 'ERROR: outage runs through jlsmooth-run\.ps1') ($text + ($o -join ' | '))
    Ok 'probe, %TMP% nowhere: nothing made there' (-not (Test-Path -LiteralPath $nowhere))

    # Add-JlsCompiledType: elevated, only with -Dir, and only a -Dir only
    # admins can change.
    $r = [string](& $GuardMod { try { Add-JlsCompiledType -TypeDefinition 'public static class JlsNeverCompiledA { }'; 'compiled' } catch { 'refused: ' + $_.Exception.Message } })
    Ok ('elevated, no folder given: refused [' + $r + ']') ($r -like 'refused: elevated, Add-Type compiles only*')
    $r = [string](& $GuardMod { param($d) try { Add-JlsCompiledType -Dir $d -TypeDefinition 'public static class JlsNeverCompiledB { }'; 'compiled' } catch { 'refused: ' + $_.Exception.Message } } $Work)
    Ok ('elevated, a folder others may change: refused [' + $r + ']') ($r -like ('refused: others can change ' + $Work + '*'))
    Ok 'refused: nothing compiled' (-not ('JlsNeverCompiledA' -as [type]) -and -not ('JlsNeverCompiledB' -as [type]))
}

Section 'every place the elevated runner and probe read, write or load code is on the list' {
    # The runner and the scripts it loads (jlsmooth-run.ps1,
    # jlsmooth-outage.ps1, jlsmooth-guard.ps1) and the probe (jlsmooth.ps1,
    # elevated when its account gets a full token), read as code (nothing
    # runs): every place that reads a file's content, writes, makes or
    # lists a folder, changes an owner or a rule, deletes, loads, compiles or
    # parses code, starts a program or registers a task, and every
    # environment variable read or set, by file, function and operation.
    # Each is on this list with the check it goes through; a new one fails
    # here until it is checked and added. Comments say where each one is
    # checked. (JlSmooth.cs: the C# list in the next section.)
    $cmdOps = @('New-Item', 'Remove-Item', 'Set-Content', 'Add-Content', 'Out-File', 'Copy-Item', 'Move-Item', 'Rename-Item', 'Set-Acl', 'Export-Csv',
        'Get-Content', 'Import-Csv', 'Get-ChildItem', 'Import-Module', 'New-Module', 'Add-Type', 'Get-Command', 'Start-Process', 'Invoke-Expression',
        'Register-ScheduledTask', 'Start-ScheduledTask', 'Stop-ScheduledTask', 'Unregister-ScheduledTask', 'Get-AuthenticodeSignature', 'icacls', 'takeown', 'cmd',
        'Add-JlsCompiledType', 'Read-JlsDataFile', 'Initialize-JlsNative', 'Resolve-Path')
    $ioOps = @('ReadAllText', 'ReadAllBytes', 'ReadAllLines', 'ReadLines', 'WriteAllText', 'WriteAllBytes', 'WriteAllLines', 'AppendAllText', 'AppendAllLines',
        'Replace', 'Move', 'Delete', 'Copy', 'Create', 'CreateText', 'Open', 'OpenRead', 'OpenWrite', 'OpenText', 'CreateDirectory', 'SetAttributes', 'Exists')
    $envOps = @('GetEnvironmentVariable', 'GetEnvironmentVariables', 'SetEnvironmentVariable', 'ExpandEnvironmentVariables', 'GetFolderPath')
    $staticOps = @{
        'System.IO.File' = $ioOps; 'System.IO.Directory' = $ioOps
        'JlSmooth.Png' = @('Save', 'Load'); 'JlSmooth.Csv' = @('Read', 'ReadKv'); 'JlSmooth.Probe' = @('WriteFrames')
        'JlsGuard.Native' = @('Read', 'CreateAdminDir')
        'Environment' = $envOps; 'System.Environment' = $envOps
    }
    $memberOps = @('SetAccessControl', 'GetFileSystemInfos', 'Delete', 'MoveTo', 'CopyTo', 'CreateSubdirectory', 'Encrypt', 'Decrypt')
    $want = @(
        # --- jlsmooth-run.ps1 (the elevated runner)
        # Modules only from the system module folder, before anything else.
        'jlsmooth-run.ps1 (script) $env:PSModulePath',
        # jlsmooth-guard.ps1, next to it; checked with this script before
        # anything is made.
        'jlsmooth-run.ps1 (script) dot-source',
        # jlsmooth-outage.ps1, outage only: checked with the scripts first.
        'jlsmooth-run.ps1 (script) New-Module',
        'jlsmooth-run.ps1 (script) dot-source',
        # Not elevated only (elevated: New-JlsRunFolders).
        'jlsmooth-run.ps1 (script) New-Item',
        # Parses jlsmooth.ps1 for its parameters: checked with the scripts.
        'jlsmooth-run.ps1 (script) Get-Command',
        # The probe task, run level Limited, powershell.exe from the system
        # folder Windows reports; the probe checks itself.
        'jlsmooth-run.ps1 (script) Register-ScheduledTask',
        'jlsmooth-run.ps1 (script) Start-ScheduledTask',
        'jlsmooth-run.ps1 (script) Stop-ScheduledTask',
        'jlsmooth-run.ps1 (script) Stop-ScheduledTask',
        # The probe log and the done file: elevated, Read-JlsDataFile below
        # -Root (one handle, no link followed, a size cap); not elevated, a
        # plain read.
        'jlsmooth-run.ps1 Read-ProbeFile Read-JlsDataFile',
        'jlsmooth-run.ps1 Read-ProbeFile [System.IO.File]::ReadAllBytes',
        # --- jlsmooth-outage.ps1
        # Run as a script only (the runner dot-sources it after its own pin).
        'jlsmooth-outage.ps1 (script) $env:PSModulePath',
        # jlsmooth-guard.ps1, next to it.
        'jlsmooth-outage.ps1 (script) dot-source',
        # powershell.exe for the SYSTEM cleanup task: signature and
        # Get-JlsWriteProblems before the task is registered.
        'jlsmooth-outage.ps1 New-JlsFirewallBackend Get-AuthenticodeSignature',
        'jlsmooth-outage.ps1 New-JlsFirewallBackend Register-ScheduledTask',
        'jlsmooth-outage.ps1 New-JlsFirewallBackend Unregister-ScheduledTask',
        # Compiles only in -TempDir (Add-JlsCompiledType).
        'jlsmooth-outage.ps1 Get-JlsConsoleSession Add-JlsCompiledType',
        # The ready file and both outage CSVs: Read-JlsDataFile.
        'jlsmooth-outage.ps1 Test-JlsReady Read-JlsDataFile',
        'jlsmooth-outage.ps1 Test-JlsOutageCopy Read-JlsDataFile',
        'jlsmooth-outage.ps1 Test-JlsOutageCopy Read-JlsDataFile',
        # --- jlsmooth-guard.ps1
        # Not elevated without -Dir: a plain Add-Type; else only in -Dir
        # after Get-JlsPathProblems on -Dir and -Path, with %TMP%, %TEMP%,
        # %LIB% and the current folder pointing there and set back after
        # (never read for a path).
        'jlsmooth-guard.ps1 Add-JlsCompiledType Add-Type',
        'jlsmooth-guard.ps1 Add-JlsCompiledType Add-Type',
        'jlsmooth-guard.ps1 Add-JlsCompiledType $env:TMP',
        'jlsmooth-guard.ps1 Add-JlsCompiledType $env:TMP',
        'jlsmooth-guard.ps1 Add-JlsCompiledType $env:TMP',
        'jlsmooth-guard.ps1 Add-JlsCompiledType $env:TEMP',
        'jlsmooth-guard.ps1 Add-JlsCompiledType $env:TEMP',
        'jlsmooth-guard.ps1 Add-JlsCompiledType $env:TEMP',
        'jlsmooth-guard.ps1 Add-JlsCompiledType $env:LIB',
        'jlsmooth-guard.ps1 Add-JlsCompiledType $env:LIB',
        'jlsmooth-guard.ps1 Add-JlsCompiledType $env:LIB',
        # The native helper: compiled with Add-JlsCompiledType -Dir (callers
        # pass -Root after checking it); not elevated only from
        # Read-JlsDataFile (elevated it throws instead).
        'jlsmooth-guard.ps1 Initialize-JlsNative Add-JlsCompiledType',
        'jlsmooth-guard.ps1 Read-JlsDataFile Initialize-JlsNative',
        'jlsmooth-guard.ps1 New-JlsRunFolders Initialize-JlsNative',
        'jlsmooth-guard.ps1 Initialize-JlsAdminOutput Initialize-JlsNative',
        # One handle per folder and file, opened relative to the one above
        # without following a link; base checked with Get-JlsReparseOnPath.
        'jlsmooth-guard.ps1 Read-JlsDataFile [JlsGuard.Native]::Read',
        # Lists without following; a junction or link is reported.
        'jlsmooth-guard.ps1 Get-JlsReparseInside .GetFileSystemInfos',
        # Lists without following; only rules are read (Get-JlsReadProblems).
        'jlsmooth-guard.ps1 Get-JlsReadInside .GetFileSystemInfos',
        'jlsmooth-guard.ps1 Initialize-JlsAdminOutput .GetFileSystemInfos',
        # Owner and rule changes: Assert-JlsNoReparse first.
        'jlsmooth-guard.ps1 Set-JlsAdminOwner .SetAccessControl',
        'jlsmooth-guard.ps1 Add-JlsAce .SetAccessControl',
        # New folders: Assert-JlsNoReparse first; owner Administrators from
        # the start, never one that is there already.
        'jlsmooth-guard.ps1 New-JlsAdminFolder [JlsGuard.Native]::CreateAdminDir',
        # The compile folder: a new name in -Dir (checked by the caller),
        # owner Administrators and protected rules from the start, checked
        # after; removed after the compile (a link in it is not followed).
        'jlsmooth-guard.ps1 New-JlsBuildFolder [System.IO.Directory]::CreateDirectory',
        'jlsmooth-guard.ps1 Add-JlsCompiledType [System.IO.Directory]::Delete',
        # Writes: a new tmp name, CreateNew; with -Base, Assert-JlsBelow
        # before the tmp file is made and before each Replace or Move.
        'jlsmooth-guard.ps1 Write-JlsFile New-Object System.IO.FileStream',
        'jlsmooth-guard.ps1 Write-JlsFile [System.IO.File]::Exists',
        'jlsmooth-guard.ps1 Write-JlsFile [System.IO.File]::Replace',
        'jlsmooth-guard.ps1 Write-JlsFile [System.IO.File]::Move',
        'jlsmooth-guard.ps1 Write-JlsFile [System.IO.File]::Delete',
        # --- jlsmooth.ps1 (the probe; elevated when its account gets a full
        # token). Modules only from the system module folder: the first
        # statement.
        'jlsmooth.ps1 (script) $env:PSModulePath',
        # jlsmooth-guard.ps1, next to it; elevated, checked admin-only with
        # the other probe files right after ($JlsProbeFiles).
        'jlsmooth.ps1 (script) dot-source',
        # -ArgsFile: elevated, Get-JlsPathProblems first; then itself again.
        'jlsmooth.ps1 (script) Get-Content',
        'jlsmooth.ps1 (script) & $PSCommandPath',
        # -LogFile and -DoneFile: in the run folder (checked before anything
        # is made); elevated, Initialize-JlsAdminOutput -Files (under the
        # admin-only -Root, no link on the way).
        'jlsmooth.ps1 Log [System.IO.File]::AppendAllText',
        'jlsmooth.ps1 (script) [System.IO.File]::WriteAllText',
        # Not elevated only (elevated: Initialize-JlsAdminOutput,
        # New-JlsAdminFolder).
        'jlsmooth.ps1 (script) New-Item',
        'jlsmooth.ps1 New-OutFolder New-Item',
        # System.Drawing from the GAC (nothing compiled); JlSmooth.cs
        # compiled with Add-JlsCompiledType -Dir -Root when elevated.
        'jlsmooth.ps1 Load-Core Add-Type',
        'jlsmooth.ps1 Load-Core Add-JlsCompiledType',
        'jlsmooth.ps1 Load-Core Add-JlsCompiledType',
        # Files in the run folder: Use-Path / Run-Path (elevated:
        # Get-JlsBelowProblems, admin-only and no link on the way) on the
        # same line or just before.
        'jlsmooth.ps1 Write-Text [System.IO.File]::WriteAllText',
        'jlsmooth.ps1 Current-App [JlSmooth.Csv]::ReadKv',
        'jlsmooth.ps1 Load-Map [JlSmooth.Csv]::ReadKv',
        'jlsmooth.ps1 Run-Fps [JlSmooth.Probe]::WriteFrames',
        'jlsmooth.ps1 Run-Latency New-Object System.IO.StreamWriter',
        'jlsmooth.ps1 Run-Quality [JlSmooth.Png]::Save',
        'jlsmooth.ps1 Mode-Selftest [JlSmooth.Png]::Save',
        'jlsmooth.ps1 Mode-Calib [JlSmooth.Png]::Save',
        'jlsmooth.ps1 Mode-Calib [JlSmooth.Csv]::Read',
        'jlsmooth.ps1 Mode-Calib [JlSmooth.Png]::Load',
        'jlsmooth.ps1 Mode-Find [JlSmooth.Png]::Save',
        'jlsmooth.ps1 Mode-Find [JlSmooth.Png]::Save',
        'jlsmooth.ps1 Mode-Shot [JlSmooth.Png]::Save',
        # The Edge profile folder: in calib-edge (New-OutFolder), then
        # Use-Path.
        'jlsmooth.ps1 Mode-Calib New-Item',
        # golden.json: one of the probe files checked at the start.
        'jlsmooth.ps1 Mode-Selftest Get-Content',
        # Edge, the page, the viewer and parsecd.exe: Assert-AdminOnly
        # before each start; default paths from the Program Files folders
        # Windows reports, not the environment.
        'jlsmooth.ps1 Mode-Calib [Environment]::GetFolderPath',
        'jlsmooth.ps1 Mode-Calib [Environment]::GetFolderPath',
        'jlsmooth.ps1 Mode-Calib Resolve-Path',
        'jlsmooth.ps1 Mode-Calib Start-Process',
        'jlsmooth.ps1 Mode-Launch [Environment]::GetFolderPath',
        'jlsmooth.ps1 Mode-Launch Start-Process',
        'jlsmooth.ps1 Mode-Launch Start-Process',
        # The runner's outage CSV and end file (the admin-only runner
        # folder) and the probe's own outage files: Use-Path first.
        'jlsmooth.ps1 Read-OutageRows [System.IO.File]::Exists',
        'jlsmooth.ps1 Read-OutageRows New-Object System.IO.FileStream',
        'jlsmooth.ps1 Read-OutageRows New-Object System.IO.StreamReader',
        'jlsmooth.ps1 Watch-Outages [System.IO.File]::Exists',
        'jlsmooth.ps1 Watch-Outages [JlSmooth.Csv]::ReadKv',
        'jlsmooth.ps1 Mode-Outage [System.IO.File]::Move',
        'jlsmooth.ps1 Mode-Outage [JlSmooth.Probe]::WriteFrames',
        'jlsmooth.ps1 Mode-Outage [System.IO.File]::Exists',
        'jlsmooth.ps1 Mode-Outage [System.IO.File]::Copy'
    )
    $got = New-Object System.Collections.Generic.List[string]
    $where = New-Object System.Collections.Generic.List[string]
    foreach ($name in @('jlsmooth-run.ps1', 'jlsmooth-outage.ps1', 'jlsmooth-guard.ps1', 'jlsmooth.ps1')) {
        $tk = $null
        $pe = $null
        $ast = [System.Management.Automation.Language.Parser]::ParseFile((Join-Path $Here $name), [ref]$tk, [ref]$pe)
        Eq ($name + ': parses') @($pe).Count 0
        $nodes = $ast.FindAll({ param($x) $x -is [System.Management.Automation.Language.CommandAst] -or $x -is [System.Management.Automation.Language.InvokeMemberExpressionAst] -or $x -is [System.Management.Automation.Language.VariableExpressionAst] }, $true)
        foreach ($x in $nodes) {
            $op = ''
            if ($x -is [System.Management.Automation.Language.VariableExpressionAst]) {
                if ($x.VariablePath.DriveName -eq 'env') { $op = '$' + $x.VariablePath.UserPath }
            }
            elseif ($x -is [System.Management.Automation.Language.CommandAst]) {
                $c = [string]$x.GetCommandName()
                $e0 = $x.CommandElements[0]
                if ([string]$x.InvocationOperator -eq 'Dot') { $op = 'dot-source' }
                elseif ([string]$x.InvocationOperator -eq 'Ampersand' -and $e0 -is [System.Management.Automation.Language.VariableExpressionAst] -and $e0.VariablePath.UserPath -eq 'PSCommandPath') { $op = '& $PSCommandPath' }
                elseif ($c -eq 'New-Object') {
                    if ($x.CommandElements.Count -gt 1 -and [string]$x.CommandElements[1].Extent.Text -match '^System\.IO\.(FileStream|StreamWriter|StreamReader)$') { $op = 'New-Object ' + $x.CommandElements[1].Extent.Text }
                }
                elseif ($c) {
                    $hit = @($cmdOps | Where-Object { $_ -eq $c })
                    if ($hit.Count -gt 0) { $op = $hit[0] }
                }
            }
            else {
                $mn = ''
                if ($x.Member -is [System.Management.Automation.Language.StringConstantExpressionAst]) { $mn = $x.Member.Value }
                if ($x.Static -and $x.Expression -is [System.Management.Automation.Language.TypeExpressionAst]) {
                    $t = $x.Expression.TypeName.FullName
                    if ($staticOps.ContainsKey($t) -and $staticOps[$t] -contains $mn) { $op = '[' + $t + ']::' + $mn }
                }
                elseif ($memberOps -contains $mn) { $op = '.' + $mn }
            }
            if (-not $op) { continue }
            $f = '(script)'
            for ($p = $x.Parent; $p; $p = $p.Parent) { if ($p -is [System.Management.Automation.Language.FunctionDefinitionAst]) { $f = $p.Name; break } }
            $got.Add($name + ' ' + $f + ' ' + $op)
            $where.Add($name + ':' + $x.Extent.StartLineNumber + ' ' + $f + ' ' + $op)
        }
    }
    foreach ($w in $where) { Write-Host ('     ' + $w) }
    $g = (@($got | Sort-Object) -join '; ')
    $e = (@($want | Sort-Object) -join '; ')
    Ok ('the places found are the places on the list (' + $got.Count + ')') ($g -ceq $e) ('found [' + $g + '] list [' + $e + ']')
    $miss = @($want | Where-Object { -not $got.Contains($_) } | Select-Object -Unique)
    $more = @($got | Where-Object { -not ($want -ccontains $_) } | Select-Object -Unique)
    if ($miss.Count -gt 0 -or $more.Count -gt 0) { Write-Host ('     on the list, not found: ' + ($miss -join '; ')); Write-Host ('     found, not on the list: ' + ($more -join '; ')) }
}

Section 'every place JlSmooth.cs reads, writes or loads a library is on the list' {
    # The probe compiles JlSmooth.cs (Add-JlsCompiledType, -Dir -Root when
    # elevated) and calls it with paths it made below -Root or the runner
    # folder (Use-Path / Run-Path: only admins can change them, no link on
    # the way). Read as text, by line and method: every file or folder call,
    # stream, bitmap load or save, process start, assembly load, environment
    # read and DllImport. A new one fails here until it is checked and added.
    $decl = '^\s*(?:(?:public|private|internal|static|protected)\s+)+[\w<>\[\],\. ]+?\s+(\w+)\s*\('
    $op = '\bFile\.\w+|\bDirectory\.\w+|\bnew (?:FileStream|StreamReader|StreamWriter|Bitmap)\(|\bbmp\.Save\(|\bProcess\.Start|\bImage\.FromFile|\bAssembly\.Load\w*|\bEnvironment\.\w+|\bLoadLibrary\w*|DllImport\("[^"]+"'
    $want = @(
        # Png.Save / Png.Load: the probe's shots and calibration PNGs, below
        # -Root or the run folder (Use-Path / Run-Path).
        'Save new Bitmap(', 'Save bmp.Save(', 'Load new Bitmap(',
        # Csv.Read / ReadKv: the calibration CSV, current.txt, the app map and
        # the outage end file, below -Root or the run folder (Use-Path /
        # Run-Path). (The elevated runner reads probe files only through
        # Read-JlsDataFile.)
        'Read File.ReadAllLines', 'ReadKv File.Exists', 'ReadKv File.ReadAllLines',
        # System DLLs by name. user32, kernel32 and advapi32 are known DLLs
        # (always the system copy); dxgi and d3d11 are looked for in the
        # folder of powershell.exe, then the system folder, before the
        # current folder and PATH (only admins can change the first two).
        'extern DllImport("user32.dll"', 'extern DllImport("user32.dll"', 'extern DllImport("user32.dll"', 'extern DllImport("user32.dll"',
        'extern DllImport("user32.dll"', 'extern DllImport("user32.dll"', 'extern DllImport("user32.dll"', 'extern DllImport("user32.dll"',
        'extern DllImport("user32.dll"', 'extern DllImport("user32.dll"', 'extern DllImport("user32.dll"', 'extern DllImport("user32.dll"',
        'extern DllImport("kernel32.dll"', 'extern DllImport("kernel32.dll"',
        'extern DllImport("advapi32.dll"', 'extern DllImport("advapi32.dll"', 'extern DllImport("advapi32.dll"', 'extern DllImport("advapi32.dll"',
        'extern DllImport("dxgi.dll"', 'extern DllImport("d3d11.dll"',
        # Probe.WriteFrames: the frames CSV, below -Root (Use-Path).
        'WriteFrames new StreamWriter(',
        # Analyzer (jlsmooth-analyze.ps1, not elevated): reads the run folder,
        # writes its summary.
        'QualitySet File.Exists', 'Run Directory.GetFiles', 'Run File.Exists', 'Run Directory.CreateDirectory',
        'Run File.WriteAllText', 'Run File.WriteAllText', 'Run File.WriteAllText'
    )
    $got = New-Object System.Collections.Generic.List[string]
    $m = '(none)'
    $n = 0
    foreach ($l in [System.IO.File]::ReadAllLines((Join-Path $Here 'JlSmooth.cs'))) {
        $n++
        $d = [regex]::Match($l, $decl)
        if ($d.Success -and $l -notmatch 'extern ') { $m = $d.Groups[1].Value }
        $mm = $m
        if ($l -match 'DllImport') { $mm = 'extern' }
        foreach ($x in [regex]::Matches($l, $op)) {
            $got.Add($mm + ' ' + $x.Value)
            Write-Host ('     JlSmooth.cs:' + $n + ' ' + $mm + ' ' + $x.Value)
        }
    }
    $g = (@($got | Sort-Object) -join '; ')
    $e = (@($want | Sort-Object) -join '; ')
    Ok ('the places found are the places on the list (' + $got.Count + ')') ($g -ceq $e) ('found [' + $g + '] list [' + $e + ']')
}

Section 'an elevated probe reads only what admins alone can change' {
    if (-not $Safe) { Write-Host 'skipped (not admin)'; return }
    $bin = Join-Path $Safe 'bin'
    $utf8 = New-Object System.Text.UTF8Encoding($false)
    function Args-Json([string]$path, $h) { [System.IO.File]::WriteAllText($path, ($h | ConvertTo-Json), $utf8) }

    # From the checkout (others may change it), with parameters others may
    # change: refused before the parameters are read.
    $a = Join-Path $Work 'elev-args.json'
    [System.IO.File]::WriteAllText($a, '{ not json')
    $o = @(& $Ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Here 'jlsmooth.ps1') -ArgsFile $a | ForEach-Object { [string]$_ })
    Eq 'checkout copy, parameters others may change: exit' $LASTEXITCODE 4
    Ok ('checkout copy: says why [' + ($o -join ' | ') + ']') (($o -join ' ') -match 'refused')

    # Admin-only scripts, parameters others may change: refused.
    $logB = Join-Path $Safe 'elev-b.log'
    Args-Json $a ([ordered]@{ Mode = 'selftest'; Root = $Safe; Run = 'elev-b'; LogFile = $logB })
    $o = @(& $Ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $bin 'jlsmooth.ps1') -ArgsFile $a | ForEach-Object { [string]$_ })
    Eq 'admin-only scripts, parameters others may change: exit' $LASTEXITCODE 4
    Ok ('admin-only scripts, parameters others may change: names the file [' + ($o -join ' | ') + ']') (($o -join ' ') -like ('*' + $a + '*'))
    Ok 'admin-only scripts, parameters others may change: nothing written' (-not (Test-Path -LiteralPath $logB) -and -not (Test-Path -LiteralPath (Join-Path $Safe 'elev-b')))

    # Admin-only scripts and parameters, output where others may write: refused.
    $a = Join-Path $Safe 'elev-c.json'
    $logC = Join-Path $Work 'elev-c.log'
    Args-Json $a ([ordered]@{ Mode = 'selftest'; Root = $Work; Run = 'elev-c'; LogFile = $logC })
    $o = @(& $Ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $bin 'jlsmooth.ps1') -ArgsFile $a | ForEach-Object { [string]$_ })
    Eq 'admin-only scripts and parameters, output others may change: exit' $LASTEXITCODE 4
    Ok ('admin-only scripts and parameters, output others may change: nothing written [' + ($o -join ' | ') + ']') (-not (Test-Path -LiteralPath $logC) -and -not (Test-Path -LiteralPath (Join-Path $Work 'elev-c')))

    # All admin-only: the probe runs; outage mode still only through the runner.
    $log = Join-Path $Safe 'outage-direct\probe.log'
    $o = @(& $Ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $bin 'jlsmooth.ps1') -Mode outage -App jerislink -Root $Safe -Run outage-direct -LogFile $log | ForEach-Object { [string]$_ })
    Eq 'outage without the runner: exit' $LASTEXITCODE 2
    $text = $(if (Test-Path -LiteralPath $log) { [System.IO.File]::ReadAllText($log) } else { '' })
    Ok 'outage without the runner: says to use jlsmooth-run.ps1' ($text -match 'ERROR: outage runs through jlsmooth-run\.ps1') ($text + ($o -join ' | '))
    Ok 'outage without the runner: logged elevated=True' ($text -match 'elevated=True') $text

    # All admin-only, but the program or page it would start is not: it
    # stops with exit 2 before starting it, the reason in its log. The fake
    # viewer is a text file, so a start would fail with another message.
    $fake = Join-Path $Work 'swap\Jerislink.exe'
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $fake) | Out-Null
    [System.IO.File]::WriteAllText($fake, 'not a program')
    $log = Join-Path $Safe 'launch-swap\probe.log'
    $o = @(& $Ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $bin 'jlsmooth.ps1') -Mode launch -App jerislink -Viewer $fake -HostIp 127.0.0.1 -Root $Safe -Run launch-swap -LogFile $log | ForEach-Object { [string]$_ })
    Eq 'viewer others may change: exit' $LASTEXITCODE 2
    $text = $(if (Test-Path -LiteralPath $log) { [System.IO.File]::ReadAllText($log) } else { '' })
    Ok 'viewer others may change: log says why and names it' ($text.Contains('others can change what it would start') -and $text.Contains($fake)) ($text + ($o -join ' | '))
    Ok 'viewer others may change: not started' (-not ($text -match 'starting ') -and -not (Test-Path -LiteralPath (Join-Path $Safe 'launch-swap\pid-jerislink.txt'))) $text

    $edgeExe = @((Join-Path ${env:ProgramFiles(x86)} 'Microsoft\Edge\Application\msedge.exe'), (Join-Path $env:ProgramFiles 'Microsoft\Edge\Application\msedge.exe')) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
    if (-not $edgeExe) { Write-Host 'page others may change: skipped (no Edge)'; return }
    $page = Join-Path $Work 'swap\page.html'
    [System.IO.File]::WriteAllText($page, '<html></html>')
    $log = Join-Path $Safe 'calib-swap\probe.log'
    $o = @(& $Ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $bin 'jlsmooth.ps1') -Mode calib -Edge $edgeExe -Page $page -Seconds 1 -Trials 1 -Root $Safe -Run calib-swap -LogFile $log | ForEach-Object { [string]$_ })
    Eq 'page others may change: exit' $LASTEXITCODE 2
    $text = $(if (Test-Path -LiteralPath $log) { [System.IO.File]::ReadAllText($log) } else { '' })
    Ok 'page others may change: log says why and names it' ($text.Contains('others can change what it would start') -and $text.Contains($page)) ($text + ($o -join ' | '))
    Ok 'page others may change: Edge not started' (-not ($text -match 'starting Edge')) $text
}

Section 'an elevated probe reusing an old run checks what is in it' {
    if (-not $Safe) { Write-Host 'skipped (not admin)'; return }
    $bin = Join-Path $Safe 'bin'
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    # An old run as the elevated runner makes it (admin-only), with the
    # leftovers each case puts in it.
    function Old-Run([string]$name) { return (& $GuardMod { param($r, $n, $s) New-JlsRunFolders -Root $r -Run $n -ProbeSid $s -ProbeElevated $true } $Safe $name $me).RunDir }
    function Target([string]$name) { $t = Join-Path $Work $name; New-Item -ItemType Directory -Force -Path $t | Out-Null; return $t }
    function Probe([string]$run, [string[]]$more) {
        $script:ProbeLog = Join-Path $Safe ($run + '\probe.log')
        $a = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $bin 'jlsmooth.ps1'), '-Root', $Safe, '-Run', $run, '-LogFile', $script:ProbeLog) + $more
        return @(& $Ps @a | ForEach-Object { [string]$_ })
    }
    function Refused-Before-Writing([string]$what, $o, [string]$path, [string]$target) {
        Eq ($what + ': exit') $LASTEXITCODE 4
        Ok ($what + ': names it [' + ($o -join ' | ') + ']') (($o -join ' ').Contains($path))
        Ok ($what + ': no log written') (-not (Test-Path -LiteralPath $script:ProbeLog))
        if ($target) { Eq ($what + ': nothing written where it points') @(Get-ChildItem -LiteralPath $target -Force).Count 0 }
    }

    # The png folder of the old run is a junction.
    $t = Target 'reuse-png-target'
    $d = Old-Run 'reuse-png'
    New-Item -ItemType Junction -Path (Join-Path $d 'png') -Target $t | Out-Null
    $o = Probe 'reuse-png' @('-Mode', 'selftest')
    Refused-Before-Writing 'old run, png folder a junction' $o (Join-Path $d 'png') $t

    # The old calibration Edge profile is a junction.
    $t = Target 'reuse-edge-target'
    $d = Old-Run 'reuse-edge'
    New-Item -ItemType Junction -Path (Join-Path $d 'calib-edge-profile') -Target $t | Out-Null
    $o = Probe 'reuse-edge' @('-Mode', 'calib', '-Seconds', '1', '-Trials', '1')
    Refused-Before-Writing 'old run, Edge profile a junction' $o (Join-Path $d 'calib-edge-profile') $t

    # An old file the probe reads (current.txt) that others may change.
    $d = Old-Run 'reuse-file'
    $cur = Join-Path $d 'current.txt'
    [System.IO.File]::WriteAllText($cur, "app=jerislink`n")
    & icacls $cur /grant '*S-1-5-32-545:M' | Out-Null
    $o = Probe 'reuse-file' @('-Mode', 'latency', '-Set', 'x')
    Refused-Before-Writing 'old run, current.txt others may change' $o $cur ''

    # An old map file that is a link to a file others may change.
    $t = Target 'reuse-link-target'
    $mapTarget = Join-Path $t 'map.txt'
    [System.IO.File]::WriteAllText($mapTarget, "app=jerislink`n")
    $d = Old-Run 'reuse-link'
    $map = Join-Path $d 'map-jerislink.txt'
    New-Item -ItemType SymbolicLink -Path $map -Target $mapTarget | Out-Null
    $o = Probe 'reuse-link' @('-Mode', 'latency', '-App', 'jerislink', '-Set', 'x')
    Refused-Before-Writing 'old run, map file a link' $o $map ''

    # Old output folders that others could read from once the probe writes
    # there: a run folder whose rules give Users read on what is made in it
    # (inherit only) and an old png others may read. Refused before writing.
    $d = Old-Run 'reuse-read'
    & icacls $d /grant '*S-1-5-32-545:(OI)(CI)(IO)RX' | Out-Null
    $o = Probe 'reuse-read' @('-Mode', 'close', '-App', 'local')
    Refused-Before-Writing 'old run, Users read on what is made in it' $o ([System.IO.Path]::GetFullPath($d) + ': S-1-5-32-545') ''
    $d = Old-Run 'reuse-read2'
    New-Item -ItemType Directory -Path (Join-Path $d 'png') | Out-Null
    $p = Join-Path $d 'png\calib-still-001.png'
    [System.IO.File]::WriteAllText($p, 'x')
    & icacls $p /grant '*S-1-5-32-545:R' | Out-Null
    $o = Probe 'reuse-read2' @('-Mode', 'close', '-App', 'local')
    Refused-Before-Writing 'old run, a png others may read' $o ($p + ': S-1-5-32-545') ''
    # A log in -Root (which lets Users read what is made in it) is not in
    # the run folder: refused before the read rules are looked at.
    $script:ProbeLog = Join-Path $Safe 'read-root.log'
    $o = @(& $Ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $bin 'jlsmooth.ps1') -Root $Safe -Run 'read-root' -LogFile $script:ProbeLog -Mode close -App local | ForEach-Object { [string]$_ })
    Refused-Before-Writing 'log in the root, not the run folder' $o ('-LogFile ' + $script:ProbeLog + ': not in') ''
    Ok 'log in the root, not the run folder: no run folder made' (-not (Test-Path -LiteralPath (Join-Path $Safe 'read-root')))

    # An old run with only what an elevated probe leaves there still runs.
    $d = Old-Run 'reuse-ok'
    [System.IO.File]::WriteAllText((Join-Path $d 'current.txt'), "app=local`n")
    New-Item -ItemType Directory -Path (Join-Path $d 'png') | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $d 'png\calib-still-001.png'), 'x')
    $o = Probe 'reuse-ok' @('-Mode', 'close', '-App', 'local')
    $text = $(if (Test-Path -LiteralPath $script:ProbeLog) { [System.IO.File]::ReadAllText($script:ProbeLog) } else { '' })
    Eq ('old run with the probe''s own files: exit [' + ($o -join ' | ') + ']') $LASTEXITCODE 0
    Ok 'old run with the probe''s own files: logged elevated=True' ($text -match 'elevated=True') $text

    # Each file or folder the probe uses below the root, checked just before
    # it uses it (deeper than the run folder: png\ and what is in it).
    $d = Old-Run 'reuse-deep'
    $png = Join-Path $d 'png'
    New-Item -ItemType Directory -Path $png | Out-Null
    $old = Join-Path $png 'A1-still-001.png'
    [System.IO.File]::WriteAllText($old, 'x')
    & icacls $old /grant '*S-1-5-32-545:M' | Out-Null
    function Below([string]$p, [string]$k) { return @(& $GuardMod { param($b, $p, $k, $o) Get-JlsBelowProblems -Base $b -Path $p -Kind $k -Owner $o } $Safe $p $k $me) }
    $bad = Below $old 'file'
    Ok ('an old PNG others may change: refused [' + ($bad -join '; ') + ']') (@($bad | Where-Object { $_ -like ($old + ': *') }).Count -ge 1)
    Eq 'a new PNG in the old png folder: no problem' ((Below (Join-Path $png 'A1-still-002.png') 'file') -join '; ') ''
    Eq 'the old png folder: no problem' ((Below $png 'dir') -join '; ') ''
    $t = Target 'reuse-deep-target'
    $j = Join-Path $d 'png2'
    New-Item -ItemType Junction -Path $j -Target $t | Out-Null
    $bad = Below (Join-Path $j 'A1-still-001.png') 'file'
    Ok ('a PNG in a junction: refused at the junction [' + ($bad -join '; ') + ']') (@($bad | Where-Object { $_ -like ($j + ': *') }).Count -ge 1)
    $bad = Below (Join-Path $Work 'x.png') 'file'
    Ok ('a file outside the root: refused [' + ($bad -join '; ') + ']') ($bad.Count -ge 1)

    # The probe checks -Run too: a runner folder name is refused before it
    # writes anything.
    $o = Probe 'p-runner' @('-Mode', 'selftest')
    Refused-Before-Writing 'probe, run name of a runner folder' $o 'p-runner' ''
    Ok 'probe, run name of a runner folder: no folder made' (-not (Test-Path -LiteralPath (Join-Path $Safe 'p-runner')))

    # Run names: the ones the tools and the runbook use pass.
    foreach ($n in @('r1', 'ci', 'ci-filtered', 'run-20261215-1030', 'A1.b_c')) {
        Eq ('run name ' + $n + ': no problem') (@(& $GuardMod { param($r, $n) Get-JlsRunNameProblems -Root $r -Run $n } $Safe $n) -join '; ') ''
    }
}

Section '-Set is one plain name; a path is in a folder only below it' {
    # -Set is one plain name, the same rule as -Run: the probe builds its
    # CSV and PNG names from it.
    function Name-Bad([string]$n) { return @(& $GuardMod { param($n) Get-JlsNameProblems -Name $n -What '-Set' } $n) }
    foreach ($n in @('A1', 'B2', 'AQ20', 'BQ10', 'calib', 'A1.b_c')) { Eq ('-Set ' + $n + ': no problem') ((Name-Bad $n) -join '; ') '' }
    foreach ($n in @('..\x', '..', '.', 'a\b', 'a/b', (Join-Path $Work 'set-abs\A'), 'C:x', '\\?\C:\x', 'a.', 'a ', ' a', 'NUL', 'com1.csv', 'a:b', '')) {
        $bad = Name-Bad $n
        Ok ('-Set [' + $n + ']: refused [' + ($bad -join '; ') + ']') ($bad.Count -ge 1 -and ($bad -join ' ').Contains('-Set [' + $n + ']'))
    }

    # A path is in a folder only below it, as Windows resolves both, and
    # each part below it is a plain name (no .., no stream after a colon).
    function Outside([string]$d, [string]$p) { return [string](& $GuardMod { param($d, $p) Get-JlsOutsideProblem -Dir $d -Path $p } $d $p) }
    $run = Join-Path $Work 'in-run\r1'
    foreach ($p in @((Join-Path $run 'A1-latency.csv'), (Join-Path $run 'png\A1-still-001.png'), (Join-Path $run 'task\x.log'), ($run + '\.\png\x.png'))) { Eq ('in the run: ' + $p) (Outside $run $p) '' }
    foreach ($p in @($run, ($run + '\'), ($run + '\..\r2\A1-latency.csv'), ($run + '\..\x.csv'), ($run + '-runner\x.end'), ($run + 'x\a.csv'), (Join-Path $Work 'x.log'), ('\\?\' + $run + '\..\x.csv'), ($run + '\a.csv:s'))) {
        $r = Outside $run $p
        Ok ('not in the run: ' + $p + ' [' + $r + ']') ($r.Length -gt 0)
    }
}

Section 'the probe writes only in this run' {
    if (-not $Safe) {
        # Not elevated, the probe refuses a -Set that is not one plain name too.
        $o = @(& $Ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Here 'jlsmooth.ps1') -Mode latency -App local -Set '..\x' -Root $Work -Run 'set-user' | ForEach-Object { [string]$_ })
        Eq 'probe, -Set ..\x: exit' $LASTEXITCODE 2
        Ok ('probe, -Set ..\x: says why [' + ($o -join ' | ') + ']') (($o -join ' ').Contains('-Set [..\x]'))
        Ok 'probe, -Set ..\x: no run folder made' (-not (Test-Path -LiteralPath (Join-Path $Work 'set-user')))
        Write-Host 'elevated probe checks skipped (not admin)'
        return
    }

    # Elevated, from the admin-only layout: a -Set, -LogFile, -DoneFile or
    # -ReadyFile that would leave this run (into the root, another run or
    # anywhere else), or an -EndFile or -OutageFile outside this run's
    # runner folder, is refused with exit 4 before anything is made or
    # written: no run folder, no log, nothing new in the root or the other
    # run.
    $bin = Join-Path $Safe 'bin'
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $other = (& $GuardMod { param($r, $n, $s) New-JlsRunFolders -Root $r -Run $n -ProbeSid $s -ProbeElevated $true } $Safe 'set-other' $me).RunDir
    function Seen { return (((Get-ChildItem -LiteralPath $Safe -Force -Name | Sort-Object) -join ',') + ' | ' + ((Get-ChildItem -LiteralPath $other -Force -Recurse -Name | Sort-Object) -join ',')) }
    function Probe([string]$run, [string[]]$more) {
        $script:ProbeLog = Join-Path $Safe ($run + '\probe.log')
        $a = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $bin 'jlsmooth.ps1'), '-Root', $Safe, '-Run', $run) + $more
        if (-not ($more -contains '-LogFile')) { $a += @('-LogFile', $script:ProbeLog) }
        return @(& $Ps @a | ForEach-Object { [string]$_ })
    }
    function Refused([string]$what, [string]$run, [string[]]$more, [string]$says) {
        $before = Seen
        $o = Probe $run $more
        Eq ($what + ': exit') $LASTEXITCODE 4
        Ok ($what + ': says why [' + ($o -join ' | ') + ']') (($o -join ' ').Contains($says))
        Ok ($what + ': no log written') (-not (Test-Path -LiteralPath $script:ProbeLog))
        Ok ($what + ': no run folder made') (-not (Test-Path -LiteralPath (Join-Path $Safe $run)))
        Eq ($what + ': nothing new in the root or the other run') (Seen) $before
    }

    # -Set out of the run: up (..\x), a full path, into another run.
    $abs = Join-Path $Safe 'set-abs-target\A'
    Refused '-Set ..\x' 'set-up' @('-Mode', 'latency', '-App', 'local', '-Set', '..\x') '-Set [..\x]'
    Refused '-Set a full path' 'set-abs' @('-Mode', 'fps', '-App', 'local', '-Content', 'heavy', '-Set', $abs) ('-Set [' + $abs + ']')
    Ok '-Set a full path: its folder not made' (-not (Test-Path -LiteralPath (Join-Path $Safe 'set-abs-target')))
    Refused '-Set into another run' 'set-rel' @('-Mode', 'quality', '-App', 'local', '-Content', 'still', '-Set', '..\set-other\A') '-Set [..\set-other\A]'

    # The files the runner names, pointed at another run or the root.
    $p = Join-Path $other 'log-out.log'
    Refused '-LogFile in another run' 'log-out' @('-Mode', 'close', '-App', 'local', '-LogFile', $p) ('-LogFile ' + $p + ': not in')
    $p = Join-Path $other 'done-out.done'
    Refused '-DoneFile in another run' 'done-out' @('-Mode', 'close', '-App', 'local', '-DoneFile', $p) ('-DoneFile ' + $p + ': not in')
    $p = Join-Path $other 'ready-out.ready'
    Refused '-ReadyFile in another run' 'ready-out' @('-Mode', 'close', '-App', 'local', '-ReadyFile', $p) ('-ReadyFile ' + $p + ': not in')
    $p = Join-Path $other 'end-out.end'
    Refused '-EndFile in another run' 'end-out' @('-Mode', 'close', '-App', 'local', '-EndFile', $p) ('-EndFile ' + $p + ': not in')
    $p = Join-Path $Safe 'outage-out.csv'
    Refused '-OutageFile in the root' 'outage-out' @('-Mode', 'close', '-App', 'local', '-OutageFile', $p) ('-OutageFile ' + $p + ': not in')
    $p = Join-Path $Safe 'end-run\x.end'
    Refused '-EndFile in the run folder, not the runner folder' 'end-run' @('-Mode', 'close', '-App', 'local', '-EndFile', $p) ('-EndFile ' + $p + ': not in')

    # The layout the runner uses still runs: log and done file in
    # <Run>\task.
    $log = Join-Path $Safe 'files-ok\task\x.log'
    $done = Join-Path $Safe 'files-ok\task\x.done'
    $o = Probe 'files-ok' @('-Mode', 'close', '-App', 'local', '-LogFile', $log, '-DoneFile', $done)
    Eq ('log and done file in <Run>\task: exit [' + ($o -join ' | ') + ']') $LASTEXITCODE 0
    Ok 'log and done file in <Run>\task: done file says 0' ((Test-Path -LiteralPath $done) -and [System.IO.File]::ReadAllText($done).Trim() -eq '0')

    # An app name in an old current.txt that is not one of the three is
    # refused, not used as part of a file name.
    $d = (& $GuardMod { param($r, $n, $s) New-JlsRunFolders -Root $r -Run $n -ProbeSid $s -ProbeElevated $true } $Safe 'cur-bad' $me).RunDir
    [System.IO.File]::WriteAllText((Join-Path $d 'current.txt'), "app=..\..\..\x`n")
    $o = Probe 'cur-bad' @('-Mode', 'latency', '-Set', 'A1')
    $text = $(if (Test-Path -LiteralPath $script:ProbeLog) { [System.IO.File]::ReadAllText($script:ProbeLog) } else { '' })
    Eq 'current.txt with app ..\..\..\x: exit' $LASTEXITCODE 2
    Ok 'current.txt with app ..\..\..\x: says why' ($text.Contains('current.txt names app [..\..\..\x]: not local, jerislink or parsec')) ($text + ($o -join ' | '))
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
    $files = @('jlsmooth.ps1', 'jlsmooth-run.ps1', 'jlsmooth-analyze.ps1', 'jlsmooth-outage.ps1', 'jlsmooth-guard.ps1', 'test\run-tests.ps1')
    $asts = @{}
    foreach ($f in $files) {
        if (-not (Test-Path -LiteralPath (Join-Path $Here $f))) { Ok ('exists: ' + $f) $false; continue }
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
    $pp = Params $asts['jlsmooth.ps1'] @('ArgsFile', 'LogFile', 'DoneFile', 'ReadyFile', 'EndFile', 'OutageFile')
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

    # Outage: the runner resets the outage CSV to the header only before it
    # starts the probe task, so the probe never reads a row of an earlier
    # call of the same run.
    $reset = @($asts['jlsmooth-run.ps1'].FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.GetCommandName() -eq 'Reset-JlsOutageCsv' }, $true))
    $start = @($asts['jlsmooth-run.ps1'].FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.GetCommandName() -eq 'Start-ScheduledTask' }, $true))
    Eq 'runner: outage CSV resets / task starts' ('{0} {1}' -f $reset.Count, $start.Count) '1 1'
    if ($reset.Count -eq 1 -and $start.Count -eq 1) { Ok 'runner: the outage CSV is reset before the probe task starts' ($reset[0].Extent.StartOffset -lt $start[0].Extent.StartOffset) }
    $probeText = [System.IO.File]::ReadAllText((Join-Path $Here 'jlsmooth.ps1'))
    Ok 'the probe does not load the outage script' (-not $probeText.Contains('jlsmooth-outage.ps1'))
    Ok 'the probe has no firewall backend' (-not $probeText.Contains('New-JlsFirewallBackend'))
}

Section 'the runner: outage only through it; elevated, only from an admin-only layout' {
    if (-not $IsAdmin) {
        # Not elevated, the probe runs from anywhere; outage mode still
        # needs the runner.
        $log = Join-Path $Work 'outage-direct\probe.log'
        $o = & $Ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Here 'jlsmooth.ps1') -Mode outage -App jerislink -Root $Work -Run outage-direct -LogFile $log
        Eq 'outage without the runner: exit' $LASTEXITCODE 2
        $text = $(if (Test-Path -LiteralPath $log) { [System.IO.File]::ReadAllText($log) } else { '' })
        Ok 'outage without the runner: says to use jlsmooth-run.ps1' ($text -match 'ERROR: outage runs through jlsmooth-run\.ps1') $text
        Write-Host 'elevated runner checks skipped (not admin)'
        return
    }
    function Runner([string]$script, [string[]]$a) { return @(& $Ps -NoProfile -ExecutionPolicy Bypass -File $script @a | ForEach-Object { [string]$_ }) }
    function Nothing-Made([string]$root, [string]$run) { return (-not (Test-Path -LiteralPath (Join-Path $root $run)) -and -not (Test-Path -LiteralPath (Join-Path $root ($run + '-runner')))) }
    $binRunner = Join-Path $Safe 'bin\jlsmooth-run.ps1'

    # Elevated, every mode: the runner refuses scripts or a run root others
    # could change or swap (here: the CI checkout and a temp folder Users
    # may write to) before it makes a folder or starts the probe.
    $o = Runner (Join-Path $Here 'jlsmooth-run.ps1') @('-Mode', 'selftest', '-Root', $Work, '-Run', 'sel-unsafe', '-TaskTimeoutMin', '1')
    Eq 'elevated runner from the checkout, selftest: exit' $LASTEXITCODE 2
    Ok ('elevated runner from the checkout, selftest: says why [' + ($o -join ' | ') + ']') (($o -join ' ') -match 'only admins can change')
    Ok 'elevated runner from the checkout, selftest: nothing made' (Nothing-Made $Work 'sel-unsafe')
    $o = Runner $binRunner @('-Mode', 'selftest', '-Root', $Work, '-Run', 'sel-root', '-TaskTimeoutMin', '1')
    Eq 'elevated runner, admin-only scripts, root others may write: exit' $LASTEXITCODE 2
    Ok ('elevated runner, admin-only scripts, root others may write: names the root [' + ($o -join ' | ') + ']') (($o -join ' ') -match 'only admins can change' -and ($o -join ' ').Contains($Work + ':'))
    Ok 'elevated runner, admin-only scripts, root others may write: nothing made' (Nothing-Made $Work 'sel-root')
    $o = Runner (Join-Path $Here 'jlsmooth-run.ps1') @('-Mode', 'outage', '-App', 'jerislink', '-Root', $Work, '-Run', 'outage-unsafe', '-TaskTimeoutMin', '1')
    Eq 'elevated runner from the checkout, outage: exit' $LASTEXITCODE 2
    Ok ('elevated runner from the checkout, outage: says why [' + ($o -join ' | ') + ']') (($o -join ' ') -match 'only admins can change')
    Ok 'elevated runner from the checkout, outage: nothing made' (Nothing-Made $Work 'outage-unsafe')

    # Outage: the runner binds the app from its own -App, so it needs one.
    $o = Runner $binRunner @('-Mode', 'outage', '-Root', $Safe, '-Run', 'out-noapp', '-TaskTimeoutMin', '1')
    Eq 'outage without -App: exit' $LASTEXITCODE 2
    Ok ('outage without -App: says so [' + ($o -join ' | ') + ']') (($o -join ' ') -match 'outage needs -App jerislink or parsec')
    Ok 'outage without -App: nothing made' (Nothing-Made $Safe 'out-noapp')

    # -Run must name one plain folder that is not a runner folder: refused
    # before anything is made.
    $o = Runner $binRunner @('-Mode', 'selftest', '-Root', $Safe, '-Run', 'x-runner', '-TaskTimeoutMin', '1')
    Eq 'run name of a runner folder: exit' $LASTEXITCODE 2
    Ok ('run name of a runner folder: says why [' + ($o -join ' | ') + ']') (($o -join ' ') -cmatch 'refused: -Run')
    Ok 'run name of a runner folder: nothing made' (Nothing-Made $Safe 'x-runner')

    # -Set must be one plain name (the probe builds file names from it):
    # refused before the layout is checked or anything is made (here a root
    # others may write, which the runner would refuse only later).
    foreach ($s in @('..\x', (Join-Path $Safe 'set-abs-target\A'), '..\set-other\A')) {
        $o = Runner $binRunner @('-Mode', 'latency', '-Root', $Work, '-Run', 'runner-set', '-Set', $s, '-TaskTimeoutMin', '1')
        Eq ('runner, -Set ' + $s + ': exit') $LASTEXITCODE 2
        Ok ('runner, -Set ' + $s + ': says why [' + ($o -join ' | ') + ']') (($o -join ' ').Contains('-Set [' + $s + ']'))
        Ok ('runner, -Set ' + $s + ': nothing made') (Nothing-Made $Work 'runner-set')
    }

    # -Root a junction, or under one, to an admin-only folder: refused before
    # anything is made or any permission changes. Run only once the guard
    # refuses it (else the runner would start the probe task).
    if ($script:JunctionRootRefused) {
        foreach ($pair in @(@((Join-Path $Safe 'jroot'), (Join-Path $Safe 'jroot-target')), @((Join-Path $Safe 'jup\root'), (Join-Path $Safe 'jup-target\root')))) {
            $r = $pair[0]; $t = $pair[1]
            $before = ((Get-ChildItem -LiteralPath $t -Force -Name | Sort-Object) -join ',') + ' ' + (Get-Acl -LiteralPath $t).Sddl
            $o = Runner $binRunner @('-Mode', 'selftest', '-Root', $r, '-Run', 'jre', '-TaskTimeoutMin', '1')
            Eq ('runner, root ' + $r + ' (a junction at or above it): exit') $LASTEXITCODE 2
            Ok ('runner, root ' + $r + ': names the junction [' + ($o -join ' | ') + ']') (($o -join ' ') -like '*junction or link*')
            Eq ('runner, root ' + $r + ': nothing made, no permission changed') (((Get-ChildItem -LiteralPath $t -Force -Name | Sort-Object) -join ',') + ' ' + (Get-Acl -LiteralPath $t).Sddl) $before
        }
    }
    else { Ok 'runner with a junction at or above -Root: not run, the guard did not refuse it' $false }

    # An old run whose runner folder has the rules it should have and links
    # in it: refused before the runner writes anything there. Run only once
    # the guard refuses it.
    if ($script:ReuseRefused) {
        $vt = Join-Path $Work 'reuse2-target'
        New-Item -ItemType Directory -Force -Path $vt | Out-Null
        $victim = Join-Path $vt 'victim.txt'
        [System.IO.File]::WriteAllText($victim, 'original')
        $me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
        $pe = [bool](& $GuardMod { Test-JlsFullTokenAccount })
        $f = & $GuardMod { param($r, $s, $e) New-JlsRunFolders -Root $r -Run 'reuse2' -ProbeSid $s -ProbeElevated $e } $Safe $me $pe
        Eq 'old run for the runner: folders made' (@($f.Problems) -join '; ') ''
        New-Item -ItemType Junction -Path (Join-Path $f.RunnerDir 'sub') -Target $vt | Out-Null
        New-Item -ItemType SymbolicLink -Path (Join-Path $f.RunnerDir 'A-outage.csv.tmp') -Target $victim | Out-Null
        function Seen { return (((Get-ChildItem -LiteralPath $f.RunnerDir -Force -Name | Sort-Object) -join ',') + ' | ' + ((Get-ChildItem -LiteralPath $f.RunDir -Force -Name | Sort-Object) -join ',') + ' | ' + ((Get-ChildItem -LiteralPath $vt -Force -Name | Sort-Object) -join ',') + ' | ' + [System.IO.File]::ReadAllText($victim)) }
        $before = Seen
        $o = Runner $binRunner @('-Mode', 'selftest', '-Root', $Safe, '-Run', 'reuse2', '-TaskTimeoutMin', '1')
        Eq 'runner, old runner folder with links in it: exit' $LASTEXITCODE 2
        Ok ('runner, old runner folder with links in it: names them [' + ($o -join ' | ') + ']') (($o -join ' ') -like ('*' + (Join-Path $f.RunnerDir 'sub') + ': junction or link*'))
        Eq 'runner, old runner folder with links in it: nothing written' (Seen) $before
    }
    else { Ok 'runner reusing a runner folder with links in it: not run, the guard did not refuse it' $false }

    # Elevated, modules load only from the system module folder: a module
    # put in a folder on $env:PSModulePath (the user's own Documents folder
    # is one) is not loaded, here for Get-Acl, which the root check uses.
    $mods = Join-Path $Work 'planted-modules'
    $canary = Join-Path $Work 'planted-canary.txt'
    New-Item -ItemType Directory -Force -Path (Join-Path $mods 'JlsPlanted') | Out-Null
    [System.IO.File]::WriteAllText((Join-Path $mods 'JlsPlanted\JlsPlanted.psm1'), ("function Get-Acl { [System.IO.File]::WriteAllText('" + $canary + "', 'loaded'); throw 'planted module' }`r`nExport-ModuleMember -Function Get-Acl`r`n"))
    $cmd = "`$env:PSModulePath = '" + $mods + ";' + `$env:PSModulePath; & '" + $binRunner + "' -Mode selftest -Root '" + $Work + "' -Run planted -TaskTimeoutMin 1; exit `$LASTEXITCODE"
    $o = @(& $Ps -NoProfile -ExecutionPolicy Bypass -Command $cmd 2>&1 | ForEach-Object { [string]$_ })
    Eq 'a module put on PSModulePath: exit' $LASTEXITCODE 2
    Ok ('a module put on PSModulePath: not loaded [' + ($o -join ' | ') + ']') (-not (Test-Path -LiteralPath $canary))
    Ok 'a module put on PSModulePath: the root still refused' (($o -join ' ') -match 'only admins can change')
}

if ($Safe) {
    & cmd /c rmdir /s /q $Safe
    Ok ('admin-only test layout removed: ' + $Safe) (-not (Test-Path -LiteralPath $Safe))
}

Write-Host ''
Write-Host ('passed ' + $script:Passes + ', failed ' + $script:Fails)
if ($script:Fails -gt 0) { exit 1 }
exit 0
