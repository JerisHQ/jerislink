<#
.SYNOPSIS
  Smoothness probe for the viewer machine (Windows PowerShell 5.1).

.DESCRIPTION
  Watches the primary screen with DXGI Desktop Duplication, finds the test
  page (jlsmooth-page.html, shown by a remote-desktop viewer or by a local
  browser) by its corner marks, reads the page's barcode on every frame and
  presses keys with SendInput. All times are QPC ticks (one clock).

  It must run in the interactive session that shows the screen. Over ssh,
  use jlsmooth-run.ps1, which starts this script as a scheduled task in that
  session with the same parameters.

  Modes
    selftest  compile check, page frames vs golden.json, DDA opens; one PNG
    calib     opens the page in a local Edge kiosk window, measures the
              probe itself (fps, key-to-screen loop, 1:1 picture check on
              the best of 5 shots); -MinFps, -MaxUncertainPct and -MinSsim
              loosen it on a test machine without a real screen (CI)
    launch    starts a viewer: -App jerislink -Viewer <exe> -HostIp <ip>
              [-Bitrate 20], or -App parsec -PeerId <id>
    find      finds the page in the app's window, saves map-<app>.txt
    shot      saves one screen PNG
    click     clicks at -X -Y
    latency   -Set <name> [-Trials 100]          -> <set>-latency.csv
    fps       -Set <name> -Content heavy|light   -> <set>-fps-<content>.csv
    outage    [-Durations 1,1,1,1,1,3,3,3,3,3] [-GapSeconds 20]
                                                 -> <A|B>-outage.csv, -outage-frames.csv
              only through jlsmooth-run.ps1 -Mode outage, elevated: the
              runner adds and removes the firewall rules, the probe watches
              the picture and stops the set when an outage does not freeze
              it; it reads the runner's outage CSV (-OutageFile) and keeps a
              copy in the run folder
    quality   -Set <name> -Content still|motion [-Frames 30|60]
                                                 -> <set>-quality-<content>.csv, png\
    close     closes the viewer (Parsec: its disconnect hotkey; parsecd is
              never stopped)

  Output goes to <Root>\<Run>\ (Root defaults to the folder above this
  script). Every CSV has a .meta.txt next to it. Exit code: 0 ok, 1 a check
  failed (the set is not valid, see the log), 2 error, 4 refused to run
  elevated (below).

  -Run must name one plain folder right under <Root> that is not a runner
  folder: letters, digits, dots, dashes and underscores, not ending in
  -runner or a dot, not a device name such as CON or NUL. -Set must be one
  plain name by the same rule (no \, / or .., not a full path). The files
  the runner names must be in this run: -LogFile, -DoneFile and -ReadyFile
  in <Run> (the runner uses <Run>\task), -EndFile and -OutageFile in
  <Run>-runner. Otherwise the probe stops (exit 2, or 4 elevated) having
  written nothing. Every file or folder it makes, writes or reads for the
  run is checked again to be in <Run> (the runner's files: <Run>-runner)
  just before it is used.

  Elevated: the probe task has run level Limited, but Windows still gives
  some accounts their full token (UAC off, or the built-in Administrator
  without FilterAdministratorToken; see the README). Then, before it reads
  its parameters, the probe checks that only SYSTEM, Administrators and
  TrustedInstaller can change or swap its own files and the arguments file.
  Before it writes it checks <Root>, every output folder, the files the
  runner named and each file and folder an old run left in <Run>: all
  admin-only, no junction or link. It exits 4 otherwise, having written
  nothing. Each file or folder below <Root> is checked again just before
  the probe reads, writes or makes it (png\ and the PNGs too), and the
  calibration Edge profile is a new folder each time
  (<Run>\calib-edge\<time>-<hex>); a problem there stops it with exit 2.
  Before it starts a program or opens a page (Edge, the page, the viewer,
  parsecd) it checks that the program is admin-only too; otherwise it stops
  with exit 2 and the reason in its log.

  Keys: before it sends any key to the app window, the probe logs its own
  integrity level and the window's, and stops when the window's is higher
  (Windows would drop the keys).
#>
param(
    [ValidateSet('selftest', 'calib', 'launch', 'find', 'shot', 'click', 'latency', 'fps', 'outage', 'quality', 'close')]
    [string]$Mode = 'selftest',
    [string]$Run = '',
    [string]$Root = '',
    [ValidateSet('', 'local', 'jerislink', 'parsec')]
    [string]$App = '',
    [string]$Set = '',
    [ValidateSet('', 'heavy', 'light', 'still', 'motion')]
    [string]$Content = '',
    [double]$Seconds = 0,
    [int]$Trials = 0,
    [int]$Frames = 0,
    [int]$Bitrate = 20,
    [string]$PeerId = '',
    [string]$Viewer = '',
    [string]$HostIp = '',
    [int]$X = -1,
    [int]$Y = -1,
    [string]$Durations = '1,1,1,1,1,3,3,3,3,3',
    [double]$GapSeconds = 20,
    [string]$Nic = '',
    [double]$MinFps = 55,
    [double]$MinSsim = 0.99,
    [double]$MaxUncertainPct = 1,
    [int]$ExpectWidth = 0,
    [int]$ExpectHeight = 0,
    [double]$ExpectHz = 0,
    [string]$ExpectAdapter = '',
    [string]$Page = '',
    [string]$Edge = '',
    [int]$HoldMs = 30,
    [int]$TimeoutMs = 1000,
    [string]$ArgsFile = '',
    [string]$LogFile = '',
    [string]$DoneFile = '',
    [string]$ReadyFile = '',
    [string]$EndFile = '',
    [string]$OutageFile = ''
)

# Modules load only from the system module folder: elevated, a module from
# a folder on PSModulePath the user may change (Documents\WindowsPowerShell\
# Modules comes first there) would run as admin the first time a command it
# exports is used (Get-Acl in the checks below is the first). Before
# anything else.
$env:PSModulePath = [System.IO.Path]::Combine($PSHOME, 'Modules')

# An elevated probe reads nothing that others could change: its own files
# and the arguments file, checked before the arguments are read. (This
# catches a wrong layout; code someone else already changed has run by now,
# so the layout itself is what keeps the scripts safe.)
. (Join-Path $PSScriptRoot 'jlsmooth-guard.ps1')
$script:Elevated = Test-JlsElevated
if ($script:Elevated) {
    $files = @($JlsProbeFiles | ForEach-Object { Join-Path $PSScriptRoot $_ })
    if ($ArgsFile) { $files += $ArgsFile }
    $refused = $false
    foreach ($f in $files) {
        $bad = @(Get-JlsPathProblems -Files @($f))
        if ($bad.Count -eq 0) { continue }
        if (-not $refused) { Write-Host 'refused: this probe runs elevated, and others can change or swap what it reads; keep the tools and the arguments where only admins can change them (README, Elevation):' }
        $refused = $true
        Write-Host ('  ' + $f)
        foreach ($l in $bad) { Write-Host ('    ' + $l) }
    }
    if ($refused) { exit 4 }
}

# jlsmooth-run.ps1 passes the parameters as a JSON file.
if ($ArgsFile) {
    $j = Get-Content -Raw -LiteralPath $ArgsFile | ConvertFrom-Json
    $h = @{}
    foreach ($p in $j.PSObject.Properties) { $h[$p.Name] = $p.Value }
    & $PSCommandPath @h
    exit $LASTEXITCODE
}

$ErrorActionPreference = 'Stop'
$Inv = [System.Globalization.CultureInfo]::InvariantCulture
$Utf8 = New-Object System.Text.UTF8Encoding($false)
$script:ExitCode = 0

function Log([string]$m) {
    $line = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss.fff', $Inv) + ' ' + $m
    Write-Host $line
    if ($LogFile) { [System.IO.File]::AppendAllText($LogFile, $line + "`r`n", $Utf8) }
}
function Fail([string]$m) { Log ('CHECK FAILED: ' + $m); $script:ExitCode = [math]::Max($script:ExitCode, 1) }
function Fmt([double]$v, [int]$dp) { return $v.ToString('F' + $dp, $Inv) }
function Write-Text([string]$path, [string]$text) { [System.IO.File]::WriteAllText((Use-Path $path), $text, $Utf8) }

# The probe reads, writes or makes a file or folder of a run only in this
# run: in the run folder, or $inDir (the runner's end and outage files, which
# it only reads: the runner folder of this run); Get-JlsOutsideProblem, so
# no name from a parameter or an old file can take it elsewhere under
# -Root. Elevated, only after checking that no one else may change or swap
# it or a folder on the way (Get-JlsBelowProblems): an old run may hold
# junctions, links or files with other permissions. Returns the path.
function Use-Path([string]$path, [string]$kind = 'file', [string]$inDir = '') {
    if (-not $inDir) { $inDir = $OutDir }
    $out = Get-JlsOutsideProblem -Dir $inDir -Path $path
    if ($out) { throw ('the probe writes and reads only in this run: ' + $out) }
    if (-not $script:Elevated) { return $path }
    $bad = @(Get-JlsBelowProblems -Base $Root -Path $path -Kind $kind -Owner $script:Me)
    if ($bad.Count -gt 0) { throw ('this probe runs elevated and others can change or swap ' + $path + ': ' + ($bad -join '; ')) }
    return $path
}

# A file (or folder) in the run folder, checked (Use-Path).
function Run-Path([string]$name, [string]$kind = 'file') { return (Use-Path (Join-Path $OutDir $name) $kind) }

# A folder in the run folder, made when missing (elevated: owner
# Administrators, an OWNER RIGHTS read rule), checked before and after.
function New-OutFolder([string]$path) {
    [void](Use-Path $path 'dir')
    if (-not (Test-Path -LiteralPath $path)) {
        if ($script:Elevated) { New-JlsAdminFolder -Path $path } else { New-Item -ItemType Directory -Force -Path $path | Out-Null }
    }
    return (Use-Path $path 'dir')
}

function MetaPath([string]$csv) { return [System.IO.Path]::ChangeExtension($csv, $null).TrimEnd('.') + '.meta.txt' }
function Write-Meta([string]$csv, $pairs, $map) {
    $sb = New-Object System.Text.StringBuilder
    foreach ($k in $pairs.Keys) { [void]$sb.Append($k + '=' + [string]$pairs[$k] + "`n") }
    if ($map) { foreach ($l in $map.Save().Split("`n")) { if ($l) { [void]$sb.Append('map.' + $l + "`n") } } }
    Write-Text (MetaPath $csv) $sb.ToString()
}

# JlSmooth.cs, compiled. Elevated, in -Root (checked admin-only by now), not
# in %TMP%, where the user could swap the compiler's files
# (Add-JlsCompiledType, jlsmooth-guard.ps1).
function Load-Core {
    if (-not ('JlSmooth.Page' -as [type])) {
        Add-Type -AssemblyName System.Drawing
        $src = Join-Path $PSScriptRoot 'JlSmooth.cs'
        if ($script:Elevated) { Add-JlsCompiledType -Dir $Root -Path $src -ReferencedAssemblies System.Drawing }
        else { Add-JlsCompiledType -Path $src -ReferencedAssemblies System.Drawing }
    }
}

function Content-Mode([string]$c) { return [JlSmooth.Analyzer]::ContentMode($c) }

function Open-Dda {
    $d = New-Object JlSmooth.Dda
    Log ($d.Open())
    return $d
}

# Next whole new screen picture (the first acquire after open always has one).
function Grab-Full($d, [int]$waitMs = 3000) {
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $waitMs) {
        $r = $d.Acquire(100)
        if ($r -eq 1) { return $d.ReadFull() }
    }
    throw ('no new screen picture within ' + $waitMs + ' ms')
}

function Screen-Size {
    return @([JlSmooth.Native]::GetSystemMetrics(0), [JlSmooth.Native]::GetSystemMetrics(1))
}

function Park-Cursor {
    $s = Screen-Size
    [JlSmooth.Ui]::Park($s[0] - 1, [int]($s[1] / 2))
}

# Elevated, the probe starts only programs (and opens only pages) that
# admins alone can change.
function Assert-AdminOnly([string[]]$files) {
    if (-not $script:Elevated) { return }
    $bad = @(Get-JlsPathProblems -Files $files)
    if ($bad.Count -gt 0) { throw ('this probe runs elevated and others can change what it would start (' + (@($files | Where-Object { $_ }) -join ', ') + '): ' + ($bad -join '; ')) }
}

# Windows drops keys a process sends to a window at a higher integrity level
# (UIPI). Logs both levels; stops when the window's is higher.
function Check-Integrity([IntPtr]$win, [string]$what) {
    $wp = [JlSmooth.Ui]::WindowPid($win)
    $mine = [JlSmooth.Ui]::IntegrityLevel($PID)
    $theirs = [JlSmooth.Ui]::IntegrityLevel($wp)
    Log ('integrity: probe ' + [JlSmooth.Ui]::LevelName($mine) + ', ' + $what + ' window pid ' + $wp + ' ' + [JlSmooth.Ui]::LevelName($theirs))
    if ([JlSmooth.Ui]::KeysBlocked($mine, $theirs)) {
        throw ('the ' + $what + ' window runs at a higher integrity level (' + [JlSmooth.Ui]::LevelName($theirs) + ') than the probe (' + [JlSmooth.Ui]::LevelName($mine) + '): Windows drops the keys. Start it at the probe''s level or lower')
    }
}

function App-Pids([string]$a) {
    $mySession = (Get-Process -Id $PID).SessionId
    switch ($a) {
        'jerislink' { return @(Get-Process -Name Jerislink -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $mySession } | ForEach-Object { $_.Id }) }
        'parsec' { return @(Get-Process -Name parsecd -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $mySession } | ForEach-Object { $_.Id }) }
        'local' {
            $prof = (Join-Path $OutDir 'calib-edge') + '\'
            return @(Get-CimInstance Win32_Process -Filter "Name='msedge.exe'" | Where-Object { $_.CommandLine -and $_.CommandLine.Contains($prof) } | ForEach-Object { [int]$_.ProcessId })
        }
    }
    return @()
}

function App-Window([string]$a) {
    $pids = [int[]](App-Pids $a)
    if ($pids.Count -eq 0) { return [IntPtr]::Zero }
    $desc = ''
    $w = [JlSmooth.Ui]::MainWindow($pids, [ref]$desc)
    if ($w -ne [IntPtr]::Zero) { Log ('window ' + $a + ': ' + $desc) }
    return $w
}

function Find-Map($d, [int]$tries) {
    for ($i = 1; $i -le $tries; $i++) {
        $img = Grab-Full $d
        $log = ''
        $m = [JlSmooth.Locate]::Find($img, [ref]$log)
        Log ('find ' + $i + ': ' + $log)
        if ($m) { return @($m, $img) }
        Start-Sleep -Milliseconds 700
    }
    return $null
}

function Save-Map([string]$a, $m) {
    Write-Text (Join-Path $OutDir ('map-' + $a + '.txt')) ($m.Save() + 'app=' + $a + "`n")
    Write-Text (Join-Path $OutDir 'current.txt') ('app=' + $a + "`n")
}

function Current-App {
    if ($App) { return $App }
    $kv = [JlSmooth.Csv]::ReadKv((Run-Path 'current.txt'))
    if (-not $kv.ContainsKey('app')) { throw 'no current.txt in the run folder: run -Mode find first (or give -App)' }
    # The app is part of file names (map-<app>.txt): only the three apps.
    $a = $kv['app']
    if (@('local', 'jerislink', 'parsec') -notcontains $a) { throw ('current.txt names app [' + $a + ']: not local, jerislink or parsec') }
    return $a
}

function Load-Map([string]$a) {
    $p = Run-Path ('map-' + $a + '.txt')
    if (-not (Test-Path -LiteralPath $p)) { throw ('no ' + $p + ': run -Mode find -App ' + $a + ' first') }
    return [JlSmooth.Map]::Load([JlSmooth.Csv]::ReadKv($p))
}

# A probe on the saved map, with the app window as the key target. Checks
# that the page still reads through the map. Keys only ever go to that
# window (the probe checks it has focus before each key), so no window is an
# error.
function Open-Probe([string]$a) {
    $m = Load-Map $a
    $d = Open-Dda
    $p = New-Object JlSmooth.Probe -ArgumentList $d, $m
    $p.Target = App-Window $a
    if ($p.Target -eq [IntPtr]::Zero) {
        $d.Close()
        throw ('no window found for ' + $a + '; keys are only sent to the app window')
    }
    try { Check-Integrity $p.Target $a } catch { $d.Close(); throw }
    Park-Cursor
    [void][JlSmooth.Ui]::Focus($p.Target)
    $rows = $p.CaptureFor(2000)
    Log ('through the saved map: ' + [JlSmooth.Probe]::Describe($rows))
    if ($p.LastValid -eq $null) {
        $p.D.Close()
        throw 'the page does not read through the saved map (moved, covered or gone): run -Mode find again'
    }
    return $p
}

function Set-PageMode($p, [int]$mode) {
    if (-not $p.SetMode($mode, 8000)) { throw ('the page did not start a new set in mode ' + $mode + ' (is the app window focused, and is the page on the host the one that came with this probe?)') }
    Log ('page mode ' + $mode)
}

function Fps-Check($recs, [int]$mode, [string]$label) {
    $fr = [JlSmooth.Analyzer]::Fps([JlSmooth.Analyzer]::Frames($recs), [JlSmooth.Probe]::Freq, $mode, $MaxUncertainPct)
    Log ('{0}: fps p50 {1} p5 {2}, interval p95 {3} ms, dropped {4}, uncertain frames {5}%, repeats {6}, garbled {7}, {8}' -f $label,
        (Fmt $fr.FpsP50 1), (Fmt $fr.FpsP5 1), (Fmt $fr.IntP95 1), $fr.Dropped, (Fmt $fr.UncertainPct 2), $fr.Repeats, $fr.Garbled,
        $(if ($fr.Ok) { 'valid' } else { 'INVALID: ' + $fr.Why }))
    return $fr
}

function Run-Fps($p, [string]$a, [string]$set, [string]$content, [double]$secs) {
    $mode = Content-Mode $content
    Set-PageMode $p $mode
    [void]$p.CaptureFor(2000)
    Log ('capturing ' + $content + ' for ' + $secs + ' s')
    $p.Busy.Clear()
    $recs = $p.CaptureFor($secs * 1000)
    Log $p.BusyText()
    $csv = Run-Path ($set + '-fps-' + $content + '.csv')
    [JlSmooth.Probe]::WriteFrames($csv, $recs)
    Write-Meta $csv ([ordered]@{ app = $a; set = $set; content = $content; mode = $mode; qpc_freq = [JlSmooth.Probe]::Freq; seconds = $secs; dda = $p.D.W.ToString() + 'x' + $p.D.H + '@' + (Fmt $p.D.Hz 2) }) $p.M
    Log ('wrote ' + $csv + ' (' + $recs.Count + ' frames)')
    $fr = Fps-Check $recs $mode ($set + ' ' + $content)
    if (-not $fr.Ok) { Fail ('fps set ' + $set + ' ' + $content + ' is not valid: ' + $fr.Why) }
    return $fr
}

function Run-Latency($p, [string]$a, [string]$set, [int]$n) {
    Set-PageMode $p 0
    [void]$p.CaptureFor(1000)
    $csv = Run-Path ($set + '-latency.csv')
    $w = New-Object System.IO.StreamWriter($csv, $false, $Utf8)
    $rnd = New-Object System.Random
    $valid = 0; $loops = New-Object System.Collections.Generic.List[double]
    try {
        $w.WriteLine([JlSmooth.Probe]::LatencyHeader)
        for ($i = 1; $i -le $n; $i++) {
            $row = $p.Trial($i, $rnd, $HoldMs, $TimeoutMs)
            $w.WriteLine($row); $w.Flush()
            $f = $row.Split(',')
            if ($f[5] -eq '1') { $valid++; $loops.Add([double]::Parse($f[4], $Inv)) }
            elseif ($i -le 3 -or $i % 20 -eq 0) { Log ('trial ' + $i + ' invalid: ' + $f[6]) }
            if ($i % 25 -eq 0) { Log ('latency ' + $i + '/' + $n + ', valid ' + $valid) }
        }
    }
    finally { $w.Close() }
    $lag = $(if ($p.LastValid) { $p.LastValid.R.Lag10 / 10.0 } else { [double]::NaN })
    Write-Meta $csv ([ordered]@{ app = $a; set = $set; mode = 0; qpc_freq = [JlSmooth.Probe]::Freq; trials = $n; hold_ms = $HoldMs; timeout_ms = $TimeoutMs; page_lag_ms = (Fmt $lag 1) }) $p.M
    $s = [JlSmooth.Stats]::Sorted($loops)
    $inval = $(if ($n -gt 0) { 100.0 * ($n - $valid) / $n } else { 100 })
    Log ('{0} latency: valid {1}/{2} ({3}% invalid), loop p50 {4} p95 {5} p99 {6} ms, page lag {7} ms' -f $set, $valid, $n, (Fmt $inval 1),
        (Fmt ([JlSmooth.Stats]::Pct($s, 0.5)) 1), (Fmt ([JlSmooth.Stats]::Pct($s, 0.95)) 1), (Fmt ([JlSmooth.Stats]::Pct($s, 0.99)) 1), (Fmt $lag 1))
    if ($inval -gt [JlSmooth.Analyzer]::MaxInvalidPct) { Fail ('latency set ' + $set + ': ' + (Fmt $inval 1) + '% invalid trials (limit ' + [JlSmooth.Analyzer]::MaxInvalidPct + '%)') }
}

# NIC used for the byte count: -Nic, or the up adapter (not Tailscale,
# Wintun or loopback) that has received the most bytes.
function Pick-Nic {
    if ($Nic) { return $Nic }
    $best = $null; $bytes = -1
    foreach ($a in @(Get-NetAdapter | Where-Object { $_.Status -eq 'Up' -and ($_.InterfaceDescription + ' ' + $_.Name) -notmatch 'Tailscale|Wintun|Loopback' })) {
        $st = Get-NetAdapterStatistics -Name $a.Name
        if ($st.ReceivedBytes -gt $bytes) { $bytes = $st.ReceivedBytes; $best = $a.Name }
    }
    return $best
}
function Nic-Rx([string]$name) {
    if (-not $name) { return [double]::NaN }
    return [double](Get-NetAdapterStatistics -Name $name).ReceivedBytes
}

function Run-Quality($p, [string]$a, [string]$set, [string]$content, [int]$shots, [double]$settleSec) {
    $mode = Content-Mode $content
    $drive = (Split-Path -Qualifier $OutDir).TrimEnd(':')
    $free = (Get-PSDrive -Name $drive).Free
    if ($free -lt 3GB) { throw ('only ' + [math]::Round($free / 1GB, 1) + ' GB free on ' + $drive + ': (need 3 GB for the PNGs)') }
    Set-PageMode $p $mode
    Log ('settling ' + $settleSec + ' s')
    [void]$p.CaptureFor($settleSec * 1000)
    [void](New-OutFolder (Join-Path $OutDir 'png'))
    $nicName = Pick-Nic
    Log ('NIC for the byte count: ' + $nicName)
    $csv = Run-Path ($set + '-quality-' + $content + '.csv')
    $nicCsv = Run-Path ($set + '-quality-' + $content + '-nic.csv')
    $rows = New-Object System.Text.StringBuilder
    [void]$rows.Append("shot,qpc,id16,mode,valid,png`n")
    $nicRows = New-Object System.Text.StringBuilder
    [void]$nicRows.Append("qpc,rx_bytes`n")
    $q0 = [System.Diagnostics.Stopwatch]::GetTimestamp(); $rx0 = Nic-Rx $nicName
    [void]$nicRows.Append($q0.ToString() + ',' + $rx0.ToString('R', $Inv) + "`n")
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $validShots = 0
    for ($i = 1; $i -le $shots; $i++) {
        while ($sw.ElapsedMilliseconds -lt ($i - 1) * 1000) { [void]$p.D.Acquire(20) }
        $img = $null
        $t = [System.Diagnostics.Stopwatch]::StartNew()
        while ($t.ElapsedMilliseconds -lt 1000) { if ($p.D.Acquire(50) -eq 1) { $img = $p.D.ReadFull(); break } }
        if ($img -eq $null) { Log ('shot ' + $i + ': no new picture within 1 s'); [void]$rows.Append($i.ToString() + ",0,-1,-1,0,`n"); continue }
        $qpc = $p.D.Fi.LastPresentTime
        $fr = [JlSmooth.Locate]::Read($img, 0, 0, $p.M)
        $rel = 'png\' + $set + '-' + $content + '-' + $i.ToString('000') + '.png'
        [JlSmooth.Png]::Save($img, (Run-Path $rel))
        if ($fr.Valid) { $validShots++ } else { Log ('shot ' + $i + ': barcode not readable (' + $fr.Reason + ')') }
        [void]$rows.Append(('{0},{1},{2},{3},{4},{5}' -f $i, $qpc, $(if ($fr.Valid) { [int]$fr.Id16 } else { -1 }), $(if ($fr.Valid) { $fr.Mode } else { -1 }), $(if ($fr.Valid) { 1 } else { 0 }), $rel) + "`n")
        [void]$nicRows.Append($qpc.ToString() + ',' + (Nic-Rx $nicName).ToString('R', $Inv) + "`n")
    }
    $q1 = [System.Diagnostics.Stopwatch]::GetTimestamp(); $rx1 = Nic-Rx $nicName
    [void]$nicRows.Append($q1.ToString() + ',' + $rx1.ToString('R', $Inv) + "`n")
    Write-Text $csv $rows.ToString()
    Write-Text $nicCsv $nicRows.ToString()
    Write-Meta $csv ([ordered]@{ app = $a; set = $set; content = $content; mode = $mode; qpc_freq = [JlSmooth.Probe]::Freq; shots = $shots; bitrate_label = $Bitrate;
            nic = $nicName; nic_rx_start = $rx0.ToString('R', $Inv); nic_rx_end = $rx1.ToString('R', $Inv); qpc_start = $q0; qpc_end = $q1 }) $p.M
    $secs = ($q1 - $q0) / [JlSmooth.Probe]::Freq
    Log ('{0} quality {1}: {2}/{3} shots readable, NIC {4} Mbps over {5} s' -f $set, $content, $validShots, $shots, (Fmt (($rx1 - $rx0) * 8 / $secs / 1e6) 2), (Fmt $secs 1))
    if ($validShots -lt 0.9 * $shots) { Fail ('quality set ' + $set + ' ' + $content + ': only ' + $validShots + ' of ' + $shots + ' shots readable') }
    return $csv
}

# ---------------------------------------------------------------- modes

function Mode-Selftest {
    $g = Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot 'golden.json') | ConvertFrom-Json
    $bad = 0
    foreach ($c in $g.cases) {
        $st = [JlSmooth.Page]::Golden([int]$c.mode, [uint32]$c.id, [int]$c.W, [int]$c.H, [int]$c.dpr4, [int]$c.patch)
        $h = [JlSmooth.Page]::Render($st).Sha256Rgba()
        if ($h -ne $c.sha256) { $bad++; Log ('golden ' + $c.name + ': got ' + $h + ' want ' + $c.sha256) }
    }
    if ($bad) { Fail ($bad.ToString() + ' page frames differ from golden.json') } else { Log ('page frames match golden.json (' + @($g.cases).Count + ' cases)') }
    $d = Open-Dda
    try {
        if ($ExpectWidth -gt 0 -and $d.W -ne $ExpectWidth) { Fail ('screen width ' + $d.W + ', expected ' + $ExpectWidth) }
        if ($ExpectHeight -gt 0 -and $d.H -ne $ExpectHeight) { Fail ('screen height ' + $d.H + ', expected ' + $ExpectHeight) }
        if ($ExpectHz -gt 0 -and [math]::Abs($d.Hz - $ExpectHz) -gt 1) { Fail ('refresh ' + (Fmt $d.Hz 2) + ' Hz, expected ' + $ExpectHz) }
        if ($ExpectAdapter -and $d.Adapter -notlike ('*' + $ExpectAdapter + '*')) { Fail ('adapter [' + $d.Adapter + '], expected *' + $ExpectAdapter + '*') }
        $img = Grab-Full $d
        $png = Run-Path 'selftest-screen.png'
        [JlSmooth.Png]::Save($img, $png)
        Log ('saved ' + $png)
        $n = 0; $sw = [System.Diagnostics.Stopwatch]::StartNew()
        while ($sw.ElapsedMilliseconds -lt 2000) { if ($d.Acquire(50) -eq 1) { $n++ } }
        Log ('new pictures in 2 s: ' + $n + ' (a still desktop gives few), reopens ' + $d.Reopens)
    }
    finally { $d.Close() }
}

function Mode-Calib {
    if (-not $Page) { $script:Page = Join-Path $PSScriptRoot 'jlsmooth-page.html' }
    if (-not $Edge) {
        # The Program Files folders Windows reports, not the environment.
        foreach ($c in @((Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft\Edge\Application\msedge.exe'), (Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'Microsoft\Edge\Application\msedge.exe'))) {
            if (Test-Path -LiteralPath $c) { $script:Edge = $c; break }
        }
    }
    if (-not $Edge) { throw 'Edge not found; give -Edge <msedge.exe>' }
    Assert-AdminOnly @($Edge, $Page)
    $secs = $(if ($Seconds -gt 0) { $Seconds } else { 60 })
    $n = $(if ($Trials -gt 0) { $Trials } else { 100 })
    $url = ([Uri](Resolve-Path -LiteralPath $Page).Path).AbsoluteUri + '?mode=1'
    # A new Edge profile for each calibration, in a folder made now (Edge
    # writes there with the probe's token); an old profile is never reused.
    $base = New-OutFolder (Join-Path $OutDir 'calib-edge')
    $prof = Join-Path $base ((Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + [guid]::NewGuid().ToString('N').Substring(0, 6))
    [void](Use-Path $prof 'dir')
    New-Item -ItemType Directory -Path $prof | Out-Null
    [void](Use-Path $prof 'dir')
    $edgeArgs = @('--user-data-dir="' + $prof + '"', '--no-first-run', '--no-default-browser-check', '--kiosk', $url, '--edge-kiosk-type=fullscreen')
    Log ('starting Edge kiosk: ' + $url)
    $proc = Start-Process -FilePath $Edge -ArgumentList $edgeArgs -PassThru
    try {
        Start-Sleep -Seconds 6
        Park-Cursor
        $win = App-Window 'local'
        if ($win -ne [IntPtr]::Zero) { [void][JlSmooth.Ui]::Focus($win) }
        $d = Open-Dda
        $found = Find-Map $d 10
        $d.Close()
        if (-not $found) { throw 'the page was not found on the screen' }
        $m = $found[0]
        Log ('map ' + $m.ToString())
        Save-Map 'local' $m
        [JlSmooth.Png]::Save($found[1], (Run-Path 'calib-find.png'))
        $p = Open-Probe 'local'
        try {
            $fr = Run-Fps $p 'local' 'calib' 'heavy' $secs
            if ($fr.FpsP50 -lt $MinFps) { Fail ('probe sees ' + (Fmt $fr.FpsP50 1) + ' fps on the local page, below ' + $MinFps) }
            Run-Latency $p 'local' 'calib' $n
            $csv = Run-Quality $p 'local' 'calib' 'still' 5 2
            # Local page: the picture is the page 1:1, so the capture and the
            # reference must match. The best shot checks the probe; a shot the
            # local browser painted badly (seen without a GPU) only warns.
            $rows = [JlSmooth.Csv]::Read((Use-Path $csv))
            $good = 0; $scored = 0
            foreach ($r in $rows) {
                if ($r['valid'] -ne '1') { continue }
                $sc = [JlSmooth.Quality]::Compare([JlSmooth.Png]::Load((Run-Path $r['png'])), $p.M, [int]$r['mode'], [uint32]$r['id16'])
                $scored++
                if ($sc.SsimAll -ge $MinSsim) { $good++ }
                Log ('calib shot ' + $r['shot'] + ': SSIM ' + (Fmt $sc.SsimAll 5) + ' PSNR ' + (Fmt $sc.PsnrAll 2) + ' dB ' + $sc.Note)
            }
            if ($good -eq 0) { Fail ('calib picture check: no shot reaches SSIM ' + $MinSsim + ' (' + $scored + ' scored)') }
            elseif ($good -lt $scored) { Log ('warning: ' + ($scored - $good) + ' of ' + $scored + ' calib shots below SSIM ' + $MinSsim + ' (local paint glitch; see the PNGs)') }
            else { Log ('calib picture check: ' + $good + ' of ' + $scored + ' shots at SSIM >= ' + $MinSsim) }
        }
        finally { $p.D.Close() }
    }
    finally {
        Close-Local $proc
    }
}

function Close-Local($proc) {
    $pids = App-Pids 'local'
    if ($proc -and -not $proc.HasExited) { [void]$proc.CloseMainWindow() }
    Start-Sleep -Seconds 3
    foreach ($i in $pids) { Stop-Process -Id $i -ErrorAction SilentlyContinue }
    if ($proc -and -not $proc.HasExited) { Stop-Process -Id $proc.Id -ErrorAction SilentlyContinue }
    Log ('closed the calibration Edge (' + @($pids).Count + ' processes)')
}

function Mode-Launch {
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    if ($App -eq 'jerislink') {
        if (-not $Viewer -or -not $HostIp) { throw 'launch jerislink needs -Viewer <path of Jerislink.exe> and -HostIp <host address>' }
        Assert-AdminOnly @($Viewer)
        $va = @('--source-ip', $HostIp, '--codec', 'h264', '--bitrate-mbps', $Bitrate, '--fps', '60', '--start-maximized')
        Log ('starting ' + $Viewer + ' ' + ($va -join ' '))
        $proc = Start-Process -FilePath $Viewer -ArgumentList $va -WorkingDirectory (Split-Path -Parent $Viewer) -PassThru
        Write-Text (Join-Path $OutDir 'pid-jerislink.txt') ($proc.Id.ToString() + "`n")
    }
    elseif ($App -eq 'parsec') {
        if (-not $PeerId) { throw 'launch parsec needs -PeerId <host peer id>' }
        $mySession = (Get-Process -Id $PID).SessionId
        $pp = @(Get-Process -Name parsecd -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $mySession -and $_.Path })
        $exe = $(if ($pp.Count -gt 0) { $pp[0].Path } else { Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'Parsec\parsecd.exe' })
        if (-not (Test-Path -LiteralPath $exe)) { throw ('parsecd.exe not found (' + $exe + ')') }
        Assert-AdminOnly @($exe)
        Log ('starting ' + $exe + ' peer_id=<given>')
        Start-Process -FilePath $exe -ArgumentList @('peer_id=' + $PeerId) | Out-Null
    }
    else { throw 'launch needs -App jerislink or -App parsec' }
    while ($sw.Elapsed.TotalSeconds -lt 20) {
        Start-Sleep -Seconds 2
        if ((App-Window $App) -ne [IntPtr]::Zero) { break }
    }
    if ((App-Window $App) -eq [IntPtr]::Zero) { Fail ('no ' + $App + ' window after 20 s') }
}

function Mode-Find {
    if (-not $App) { throw 'find needs -App local, jerislink or parsec' }
    Park-Cursor
    $win = App-Window $App
    if ($win -ne [IntPtr]::Zero) { if (-not [JlSmooth.Ui]::Focus($win)) { Log 'warning: could not bring the window to the front' } }
    else { Log ('warning: no window for ' + $App) }
    Start-Sleep -Milliseconds 500
    $d = Open-Dda
    try { $found = Find-Map $d 10 } finally { $d.Close() }
    if (-not $found) {
        $png = Run-Path ('find-' + $App + '-failed.png')
        $d2 = Open-Dda; try { [JlSmooth.Png]::Save((Grab-Full $d2), $png) } finally { $d2.Close() }
        Fail ('page not found on the screen; picture in ' + $png)
        return
    }
    $m = $found[0]
    Save-Map $App $m
    $png = Run-Path ('find-' + $App + '.png')
    [JlSmooth.Png]::Save($found[1], $png)
    Log ('map ' + $m.ToString())
    Log ('shown at ' + (Fmt ($m.Sx * 100) 1) + '% of the page size; saved ' + $png)
    $p = Open-Probe $App
    try {
        $rows = $p.CaptureFor(3000)
        Log ('3 s: ' + [JlSmooth.Probe]::Describe($rows) + ', page mode ' + $p.LastValid.R.Mode + ', page ' + $p.LastValid.R.W + 'x' + $p.LastValid.R.H + ' dpr4 ' + $p.LastValid.R.Dpr4)
    }
    finally { $p.D.Close() }
}

function Mode-Shot {
    $d = Open-Dda
    try {
        $png = Run-Path ('shot-' + (Get-Date -Format 'HHmmss') + '.png')
        [JlSmooth.Png]::Save((Grab-Full $d), $png)
        Log ('saved ' + $png)
    }
    finally { $d.Close() }
}

function Mode-Click {
    if ($X -lt 0 -or $Y -lt 0) { throw 'click needs -X and -Y (screen pixels)' }
    [JlSmooth.Ui]::Click($X, $Y)
    Log ('clicked ' + $X + ',' + $Y)
}

function Mode-Latency {
    if (-not $Set) { throw 'latency needs -Set <name>' }
    $a = Current-App
    $p = Open-Probe $a
    try { Run-Latency $p $a $Set $(if ($Trials -gt 0) { $Trials } else { 100 }) } finally { $p.D.Close() }
}

function Mode-Fps {
    if (-not $Set) { throw 'fps needs -Set <name>' }
    if ($Content -ne 'heavy' -and $Content -ne 'light') { throw 'fps needs -Content heavy or light' }
    $a = Current-App
    $p = Open-Probe $a
    try { [void](Run-Fps $p $a $Set $Content $(if ($Seconds -gt 0) { $Seconds } else { 90 })) } finally { $p.D.Close() }
}

function Mode-Quality {
    if (-not $Set) { throw 'quality needs -Set <name>' }
    if ($Content -ne 'still' -and $Content -ne 'motion') { throw 'quality needs -Content still or motion' }
    $a = Current-App
    $n = $(if ($Frames -gt 0) { $Frames } elseif ($Content -eq 'still') { 30 } else { 60 })
    $p = Open-Probe $a
    try { [void](Run-Quality $p $a $Set $Content $n $(if ($Content -eq 'still') { 10 } else { 2 })) } finally { $p.D.Close() }
}

# The outage CSV as the runner last wrote it (read with sharing, so the
# runner can replace it meanwhile); no rows while it is missing.
function Read-OutageRows([string]$path) {
    if (-not [System.IO.File]::Exists((Use-Path $path 'file' $RunnerDir))) { return @() }
    $text = $null
    try {
        $fs = New-Object System.IO.FileStream($path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, ([System.IO.FileShare]::ReadWrite -bor [System.IO.FileShare]::Delete))
        try { $text = (New-Object System.IO.StreamReader($fs)).ReadToEnd() } finally { $fs.Dispose() }
    }
    catch { return @() }
    return @($text | ConvertFrom-Csv)
}

# Follows the outages jlsmooth-run.ps1 runs: each row it adds to the outage
# CSV is checked 1 s after its unblock. The picture must have stood still
# for at least 80% of the outage; the first outage where it did not (or
# whose block did not happen) ends the set: the probe stops, and the runner
# sees that and runs no more outages. Returns once the runner wrote the end
# file (code, program, note).
function Watch-Outages($p, [string]$csv, $durs) {
    $freq = [JlSmooth.Probe]::Freq
    $wait = [System.Diagnostics.Stopwatch]::StartNew()
    $limit = 120 + ($durs | Measure-Object -Sum).Sum + $durs.Count * ($GapSeconds + 30)
    $checked = 0
    while ($true) {
        Start-Sleep -Milliseconds 250
        $ended = [System.IO.File]::Exists((Use-Path $EndFile 'file' $RunnerDir))
        if ($ended -and -not $script:OutageEnd) { $script:OutageEnd = [JlSmooth.Csv]::ReadKv((Use-Path $EndFile 'file' $RunnerDir)) }
        $rows = @(Read-OutageRows $csv)
        $now = [System.Diagnostics.Stopwatch]::GetTimestamp()
        while ($checked -lt $rows.Count) {
            $r = $rows[$checked]
            $n = [int]$r.n; $s = [double]::Parse($r.seconds, $Inv)
            $tb = [long]::Parse($r.t_block_qpc, $Inv); $tu = [long]::Parse($r.t_unblock_qpc, $Inv); $left = [int]$r.rules_left
            if ($tb -gt 0 -and $now -lt $tu + $freq) { break }
            $checked++
            if ($tb -le 0) { Fail ('outage ' + $n + ': the block did not happen (' + $r.note + ')'); return }
            $fz = [JlSmooth.Analyzer]::FreezeFromRecs($p.Snapshot(), $tu, $freq)
            Log ('outage {0} ({1} s): blocked {2} ms, picture still for {3} ms, rules left {4} {5}' -f $n, $s, (Fmt (($tu - $tb) * 1000.0 / $freq) 0), (Fmt $fz 0), $left, $r.note)
            if ($left -ne 0) { throw ('firewall rules left after outage ' + $n + ' (jlsmooth-run.ps1 says how to remove them)') }
            if (-not ($fz -ge 0.8 * $s * 1000)) { Fail ('outage ' + $n + ': the picture did not stop (' + (Fmt $fz 0) + ' ms < 80% of ' + $s + ' s); the firewall rule does not cut this stream. Stop and report.'); return }
        }
        if ($ended -and $checked -ge $rows.Count) { break }
        if ($wait.Elapsed.TotalSeconds -gt $limit) { Fail ('no end of the outage set from jlsmooth-run.ps1 within ' + [int]$limit + ' s'); return }
    }
    $e = $script:OutageEnd
    $code = $(if ($e.ContainsKey('code')) { [int]$e['code'] } else { 2 })
    $note = $(if ($e.ContainsKey('note')) { $e['note'] } else { '' })
    if ($note) { Log ('jlsmooth-run.ps1: ' + $note) }
    if ($code -ge 2) { throw ('the outage set ended with an error in jlsmooth-run.ps1: ' + $note) }
    if ($code -eq 1) { Fail $note }
    elseif ($checked -lt $durs.Count) { Fail ($checked + ' of ' + $durs.Count + ' outages done') }
}

# The firewall work is done by jlsmooth-run.ps1 (elevated, over ssh); this
# probe only watches the screen. It writes ReadyFile (the app and this
# session; the runner only checks them against its own) once its capture
# runs, then follows the outages (Watch-Outages) in the runner's outage CSV
# (OutageFile, in the runner's folder). The probe writes the frames CSV,
# the meta file and a copy of the outage CSV, which the runner compares
# with its own.
function Mode-Outage {
    if (-not $ReadyFile -or -not $EndFile -or -not $OutageFile) { throw 'outage runs through jlsmooth-run.ps1 -Mode outage (elevated), which adds the firewall rules; the probe only watches the screen' }
    $a = Current-App
    if ($a -ne 'jerislink' -and $a -ne 'parsec') { throw 'outage needs app jerislink or parsec' }
    $letter = $(if ($a -eq 'jerislink') { 'A' } else { 'B' })
    $durs = @($Durations.Split(',') | Where-Object { $_.Trim() } | ForEach-Object { [double]::Parse($_.Trim(), $Inv) })
    $p = Open-Probe $a
    $freq = [JlSmooth.Probe]::Freq
    $csv = Run-Path ($letter + '-outage.csv')
    $framesCsv = Run-Path ($letter + '-outage-frames.csv')
    $recs = $null
    $script:OutageEnd = $null
    try {
        Set-PageMode $p 1
        $p.StartBackground()
        Start-Sleep -Seconds 6
        Log ('frames before the first outage: ' + $p.BackgroundCount + '; jlsmooth-run.ps1 runs ' + $durs.Count + ' outages')
        $tmp = $ReadyFile + '.tmp'
        Write-Text $tmp (([ordered]@{ app = $a; session = (Get-Process -Id $PID).SessionId }) | ConvertTo-Json -Compress)
        [System.IO.File]::Move((Use-Path $tmp), (Use-Path $ReadyFile))
        Watch-Outages $p $OutageFile $durs
    }
    finally {
        try { if ($p.BackgroundRunning) { $recs = $p.StopBackground() } }
        catch { Log ('ERROR: ' + $_.Exception.Message); $script:ExitCode = 2 }
        $p.D.Close()
        if ($recs) { [JlSmooth.Probe]::WriteFrames((Use-Path $framesCsv), $recs) }
        if ([System.IO.File]::Exists((Use-Path $OutageFile 'file' $RunnerDir))) { [System.IO.File]::Copy($OutageFile, (Use-Path $csv), $true) }
        $prog = $(if ($script:OutageEnd -and $script:OutageEnd.ContainsKey('program')) { $script:OutageEnd['program'] } else { '' })
        Write-Meta $csv ([ordered]@{ app = $a; qpc_freq = $freq; program = $prog; durations = $Durations; gap_seconds = $GapSeconds; mode = 1 }) $p.M
    }
    Log ('wrote ' + $framesCsv + ' and ' + $csv + ' (a copy of the outage CSV of jlsmooth-run.ps1)')
}

function Mode-Close {
    $a = $(if ($App) { $App } else { Current-App })
    if ($a -eq 'jerislink') {
        $pids = App-Pids 'jerislink'
        foreach ($i in $pids) { $pr = Get-Process -Id $i -ErrorAction SilentlyContinue; if ($pr) { [void]$pr.CloseMainWindow() } }
        Start-Sleep -Seconds 5
        foreach ($i in $pids) { if (Get-Process -Id $i -ErrorAction SilentlyContinue) { Stop-Process -Id $i; Log ('stopped Jerislink pid ' + $i) } }
        Log ('closed ' + @($pids).Count + ' Jerislink process(es)')
    }
    elseif ($a -eq 'parsec') {
        $win = App-Window 'parsec'
        if ($win -eq [IntPtr]::Zero) { Fail 'no Parsec window in this session'; return }
        Check-Integrity $win 'parsec'
        if (-not [JlSmooth.Ui]::Focus($win)) { Log 'warning: could not bring the Parsec window to the front' }
        [JlSmooth.Ui]::Chord([uint16[]]@([JlSmooth.Ui]::ScanCtrl, [JlSmooth.Ui]::ScanAlt, [JlSmooth.Ui]::ScanBacktick), 80)
        Log 'sent the Parsec disconnect hotkey (Ctrl+Alt+`); parsecd keeps running'
    }
    elseif ($a -eq 'local') { Close-Local $null }
}

# ---------------------------------------------------------------- main

if (-not $Root) { $Root = Split-Path -Parent $PSScriptRoot }
if (-not $Run) { $Run = 'run-' + (Get-Date -Format 'yyyyMMdd-HHmm') }
$script:Me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
# -Run names one plain folder right under -Root, not a runner folder.
$nameBad = @(Get-JlsRunNameProblems -Root $Root -Run $Run)
if ($nameBad.Count -gt 0) {
    Write-Host ('refused: -Run must name one plain folder right under -Root that is not a runner folder: ' + ($nameBad -join '; '))
    exit $(if ($script:Elevated) { 4 } else { 2 })
}
$OutDir = Join-Path $Root $Run
$RunnerDir = Join-Path $Root ($Run + '-runner')
# -Set is one plain name (the probe builds file names from it), and the
# files the runner names are in this run: what the probe writes (-LogFile,
# -DoneFile, -ReadyFile) in the run folder, what it only reads (-EndFile,
# -OutageFile) in the runner folder. Checked before anything is made; each
# file or folder is checked again where it is used (Use-Path).
$pathBad = @()
if ($Set) { $pathBad += @(Get-JlsNameProblems -Name $Set -What '-Set') }
foreach ($f in @(@('-LogFile', $LogFile, $OutDir), @('-DoneFile', $DoneFile, $OutDir), @('-ReadyFile', $ReadyFile, $OutDir), @('-EndFile', $EndFile, $RunnerDir), @('-OutageFile', $OutageFile, $RunnerDir))) {
    if ($f[1]) { $pathBad += @(Get-JlsOutsideProblem -Dir $f[2] -Path $f[1] | ForEach-Object { $f[0] + ' ' + $_ }) }
}
if ($pathBad.Count -gt 0) {
    Write-Host ('refused: -Set must be one plain name, and the probe writes only in ' + $OutDir + ' and reads the runner''s files only in ' + $RunnerDir + ':')
    foreach ($l in $pathBad) { Write-Host ('  ' + $l) }
    exit $(if ($script:Elevated) { 4 } else { 2 })
}
# Output folders: the run folder and the folders of the files the runner
# named. Elevated, only admin-only ones under an admin-only root, and
# nothing in an old run folder that others may change or swap.
$outDirs = @($OutDir)
foreach ($f in @($LogFile, $DoneFile, $ReadyFile)) { if ($f) { $outDirs += [System.IO.Path]::GetDirectoryName([System.IO.Path]::GetFullPath($f)) } }
$outDirs = @($outDirs | Select-Object -Unique)
if ($script:Elevated) {
    $files = @($LogFile, $DoneFile, $ReadyFile, $(if ($ReadyFile) { $ReadyFile + '.tmp' } else { '' }), $EndFile, $OutageFile)
    $bad = @()
    try { $bad = @(Initialize-JlsAdminOutput -Root $Root -Dirs $outDirs -Files $files -RunDir $OutDir -Owner $script:Me) }
    catch { $bad = @($_.Exception.Message) }
    if ($bad.Count -gt 0) {
        Write-Host 'refused: this probe runs elevated, and others can change or swap where it would write or what an old run left there; use a -Root only admins can change and a new -Run (README, Elevation):'
        foreach ($l in $bad) { Write-Host ('  ' + $l) }
        exit 4
    }
}
else { foreach ($d in $outDirs) { New-Item -ItemType Directory -Force -Path $d | Out-Null } }
try {
    Log ('jlsmooth ' + $Mode + ' run=' + $Run + ' app=' + $App + ' set=' + $Set + ' content=' + $Content + ' user=' + [Environment]::UserName + ' session=' + (Get-Process -Id $PID).SessionId +
        ' elevated=' + $script:Elevated)
    Load-Core
    switch ($Mode) {
        'selftest' { Mode-Selftest }
        'calib' { Mode-Calib }
        'launch' { Mode-Launch }
        'find' { Mode-Find }
        'shot' { Mode-Shot }
        'click' { Mode-Click }
        'latency' { Mode-Latency }
        'fps' { Mode-Fps }
        'outage' { Mode-Outage }
        'quality' { Mode-Quality }
        'close' { Mode-Close }
    }
}
catch {
    Log ('ERROR: ' + $_.Exception.Message)
    if ($_.ScriptStackTrace) { Log $_.ScriptStackTrace }
    $script:ExitCode = 2
}
finally {
    Log ('exit ' + $script:ExitCode)
    if ($DoneFile) { [System.IO.File]::WriteAllText($DoneFile, [string]$script:ExitCode) }
}
exit $script:ExitCode
