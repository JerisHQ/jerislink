# pwsh -NoProfile -File .github/scripts/windows-host-dda-ci.test.ps1
# Tests for windows-host-dda-ci.psm1. Plain PowerShell, no Pester or other
# module. The bench and probe lines are the ones windows-host logged on the
# GitHub runner (run 46283548928); the target= fields and the failures are
# made up in the host's own formats.

$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $PSScriptRoot 'windows-host-dda-ci.psm1') -Force

$ts = '2026-11-29 16:24:24.923 '
function L([string]$s) { return "$ts$s" }

$ddaStart = L 'bench.start backend=dda adapter="Microsoft Basic Render Driver" output="\\.\DISPLAY1" index=0 outputs=1 luid=0x69cc fps=1 bitrate_mbps=25 max_size=1920x1080 seconds=3'
$ddaStop = L 'bench.stop pipeline=threaded backend=dda fps=1 stop_ms=1.1'
$gdiStart = L 'bench.start backend=gdi gdi primary captureblt=on fps=1 bitrate_mbps=25 max_size=1920x1080 seconds=3'
$gdiStop = L 'bench.stop pipeline=threaded backend=gdi fps=1 stop_ms=0.4'
$serial = L 'bench.result pipeline=serial backend=dda captureblt=n/a size=1024x768 sent=3'

$failed = 0
$count = 0
function Check([string]$name, [scriptblock]$run, [string]$want) {
  # $want: "=value" for a result, "!prefix" for an error starting with it.
  $script:count++
  $got = $null
  try { $got = '=' + (& $run) } catch { $got = '!' + $_.Exception.Message }
  $pass = if ($want.StartsWith('!')) { $got.StartsWith($want) } else { $got -eq $want }
  if ($pass) {
    Write-Host "ok   $name"
  } else {
    $script:failed++
    Write-Host "FAIL $name`: want '$want', got '$got'"
  }
}

function Reason([int]$code, [string[]]$lines) {
  $r = Get-DdaUnsupportedReason -ExitCode $code -Output $lines
  if ($null -eq $r) { return '<none>' }
  return $r
}

# --- Get-DdaUnsupportedReason: only these say DDA cannot run here.
$unsupported = @(
  'dda.no_output'
  'dda.no_output display_config.query err=5'
  'dda.no_output want=index 0 have=none'
  'dda.no_output want=\\.\DISPLAY99 have=none display_config.name err=31'
  'dda.device hr=0x887a0004 (unsupported)'
  'dda.duplicate hr=0x887a0004 (unsupported)'
  'dda.duplicate hr=0x80070005 (access_denied)'
  'dda.duplicate hr=0x887a0028 (session_disconnected)'
)
foreach ($e in $unsupported) {
  Check "bench exit 2 with '$e' is unsupported" { Reason 2 @((L "bench.capture FAIL $e")) } "=$e"
  Check "probe exit 2 with '$e' is unsupported" { Reason 2 @((L 'probe.outputs none'), (L "probe.capture FAIL $e")) } "=$e"
}

# Anything else is not.
$other = @(
  'dda.factory hr=0x80004005'
  'dda.output1 hr=0x80004002'
  'dda.device hr=0x887a0005 (device_removed)'
  'dda.duplicate hr=0x887a0022 (not_currently_available)'
  'dda.duplicate hr=0x80070057 (invalid_arg)'
  'dda.duplicate hr=0x887a0004 (unsupported) extra'
  'dda.duplicate hr=0x887A0004 (UNSUPPORTED)'
  'dda.staging hr=0x887a0004 (unsupported)'
  'dda.rotation_unknown rotation=9 output_rotation=9'
  'dda.disabled dda.format 87'
  'dda.no_output want=index 0 targets=0 have=0=\\.\DISPLAY1 "Microsoft Basic Render Driver" 0,0 1024x768 luid=0x69cc target=none'
  'dda.no_output want=index 1 have=0=\\.\DISPLAY1 "Microsoft Basic Render Driver" 0,0 1024x768 luid=0x69cc target=none'
  'dda.no_output want=index 0 pinned=\\.\DISPLAY1 luid=0x69cc target=0x69cc:1 monitor="\\?\DISPLAY#PSCCDD0#1&2&UID1#{x}" edid=0x6342:0xcdd0 have=none'
  'dda.no_output want=index 0 targets=1 target_identity=none have=0=\\.\DISPLAY1 "Microsoft Basic Render Driver" 0,0 1024x768 luid=0x69cc target=0x69cc:1 monitor="" edid=none target_identity=none'
  'dda.no_output extra'
  'no frame in 2 s (timeout)'
  'lost dda.acquire hr=0x887a0026 (access_lost)'
)
foreach ($e in $other) {
  Check "exit 2 with '$e' is not unsupported" { Reason 2 @((L "bench.capture FAIL $e")) } '=<none>'
}
$dup = 'dda.duplicate hr=0x887a0004 (unsupported)'
Check 'exit 0 is not unsupported' { Reason 0 @((L "bench.capture FAIL $dup")) } '=<none>'
Check 'exit 1 is not unsupported' { Reason 1 @((L "bench.capture FAIL $dup")) } '=<none>'
Check 'exit 3 (encoder) is not unsupported' { Reason 3 @((L "bench.capture FAIL $dup")) } '=<none>'
Check 'exit 4 (no frame) is not unsupported' { Reason 4 @((L "bench.capture FAIL $dup")) } '=<none>'
Check 'exit -1073741819 (crash) is not unsupported' { Reason -1073741819 @() } '=<none>'
Check 'exit 2 with no log is not unsupported' { Reason 2 $null } '=<none>'
Check 'exit 2 with no FAIL line is not unsupported' { Reason 2 @($ddaStart) } '=<none>'
Check 'a capture that opened and then failed is not unsupported' { Reason 2 @($ddaStart, (L "bench.capture FAIL $dup")) } '=<none>'
Check 'a probe that opened and then failed is not unsupported' {
  Reason 2 @((L 'probe.capture backend=dda adapter="x"'), (L "probe.capture FAIL $dup")) } '=<none>'
Check 'two FAIL lines are not unsupported' { Reason 2 @((L "bench.capture FAIL $dup"), (L "bench.capture FAIL $dup")) } '=<none>'
Check 'a FAIL line without the time stamp is not unsupported' { Reason 2 @("bench.capture FAIL $dup") } '=<none>'
Check 'a FAIL line from another part is not unsupported' { Reason 2 @((L "probe.audio FAIL $dup")) } '=<none>'

# --- Test-BenchStop.
function Stop1([string]$backend, [int]$code, [string[]]$lines) {
  $r = Test-BenchStop -Backend $backend -ExitCode $code -Output $lines
  if ($r.Status -eq 'ok') { return "ok $($r.Ms)" }
  return "$($r.Status) $($r.Reason)"
}
Check 'gdi exit 0 with stop_ms 0.4 is ok' { Stop1 gdi 0 @($gdiStart, $gdiStop) } '=ok 0.4'
Check 'dda exit 0 with stop_ms 1.1 is ok' { Stop1 dda 0 @($ddaStart, $serial, $ddaStop) } '=ok 1.1'
Check 'dda stop_ms 249.9 is ok' { Stop1 dda 0 @($ddaStart, (L 'bench.stop pipeline=threaded backend=dda fps=1 stop_ms=249.9')) } '=ok 249.9'
Check 'dda stop_ms 250 fails' { Stop1 dda 0 @($ddaStart, (L 'bench.stop pipeline=threaded backend=dda fps=1 stop_ms=250.0')) } '!dda stop() took 250 ms'
Check 'gdi stop_ms 1000.2 fails' { Stop1 gdi 0 @($gdiStart, (L 'bench.stop pipeline=threaded backend=gdi fps=1 stop_ms=1000.2')) } '!gdi stop() took 1000.2 ms'
Check 'dda exit 2 unsupported is skipped' { Stop1 dda 2 @((L "bench.capture FAIL $dup")) } "=skip $dup"
Check 'dda exit 2 with no outputs is skipped' { Stop1 dda 2 @((L 'bench.capture FAIL dda.no_output')) } '=skip dda.no_output'
Check 'gdi exit 2 is never skipped' { Stop1 gdi 2 @((L 'bench.capture FAIL dda.no_output')) } '!video bench --capture gdi --fps 1 exit 2'
# Pepper's case 1: bench.stop was printed, but the run failed after it.
Check 'dda exit 4 after bench.stop fails' { Stop1 dda 4 @($ddaStart, $ddaStop, (L 'bench.capture FAIL no frame sent in 10 s')) } '!video bench --capture dda --fps 1 exit 4'
Check 'dda exit 3 after bench.stop fails' { Stop1 dda 3 @($ddaStart, $ddaStop) } '!video bench --capture dda --fps 1 exit 3'
Check 'gdi exit 3 after bench.stop fails' { Stop1 gdi 3 @($gdiStart, $gdiStop) } '!video bench --capture gdi --fps 1 exit 3'
# Pepper's case 2: no bench.stop line, and not a DDA that cannot run here.
Check 'dda exit 2 lost after it opened fails' {
  Stop1 dda 2 @($ddaStart, (L 'bench.capture FAIL lost dda.acquire hr=0x887a0026 (access_lost)')) } '!video bench --capture dda --fps 1 exit 2'
Check 'dda exit 2 with another DDA error fails' {
  Stop1 dda 2 @((L 'bench.capture FAIL dda.duplicate hr=0x887a0022 (not_currently_available)')) } '!video bench --capture dda --fps 1 exit 2'
Check 'dda exit 3 before bench.stop fails' { Stop1 dda 3 @($ddaStart) } '!video bench --capture dda --fps 1 exit 3'
Check 'dda crash with no log fails' { Stop1 dda -1073741819 $null } '!video bench --capture dda --fps 1 exit -1073741819'
Check 'dda exit 1 fails' { Stop1 dda 1 @() } '!video bench --capture dda --fps 1 exit 1'
Check 'dda exit 0 with no bench.stop fails' { Stop1 dda 0 @($ddaStart) } '!dda exit 0 with 0 bench.stop lines'
Check 'dda exit 0 with no bench.start fails' { Stop1 dda 0 @($ddaStop) } '!dda exit 0 with 0 bench.start backend=dda lines'
Check 'dda exit 0 that ran on gdi fails' { Stop1 dda 0 @($gdiStart, $gdiStop) } '!dda exit 0 with 0 bench.start backend=dda lines'
Check 'dda exit 0 whose threaded stop is gdi fails' { Stop1 dda 0 @($ddaStart, $gdiStop) } '!dda bench.stop line not understood'
Check 'dda exit 0 with two bench.stop lines fails' { Stop1 dda 0 @($ddaStart, $ddaStop, $ddaStop) } '!dda exit 0 with 2 bench.stop lines'
Check 'dda exit 0 with no stop_ms fails' { Stop1 dda 0 @($ddaStart, (L 'bench.stop pipeline=threaded backend=dda fps=1')) } '!dda bench.stop line not understood'

# --- Get-OutputTargets.
$basic = '0=\\.\DISPLAY1 "Microsoft Basic Render Driver" 0,0 1024x768 luid=0x69cc'
$mon = '0x69cc:4352 monitor="\\?\DISPLAY#MSH062E#5&2cd4cbf0&0&UID4352#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}" edid=none'
$mon2 = '0x69cc:4353 monitor="\\?\DISPLAY#MSH062E#5&2cd4cbf0&0&UID4353#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}" edid=0x6836:0x62e'
$out2 = '1=\\.\DISPLAY2 "Virtual Display" 1024,0 1920x1080 luid=0x1c3d4 target=0x1c3d4:4357 monitor="\\?\DISPLAY#PSCCDD0#1&2&UID4357#{x}" edid=0x6342:0xcdd0'
# Reviews of #86 r3 and r4: a target with no device path names no monitor,
# with EDID ids (a model's) or without.
$edidOnly = '0x69cc:7 monitor="" edid=0x6342:0xcdd0 target_identity=none'
$bare = '0x69cc:7 monitor="" edid=none target_identity=none'
function Targets([string]$rest, [int]$index = 0) {
  return (Get-OutputTargets -Line (L "probe.outputs $rest") -Index $index) -join ' | '
}
Check 'one target' { Targets "$basic target=$mon" } "=$mon"
Check 'target=none' { Targets "$basic target=none" } '='
Check 'target=none, detached' { Targets "$basic target=none detached" } '='
Check 'two targets (cloned)' { Targets "$basic target=$mon target=$mon2" } "=$mon | $mon2"
Check 'an empty monitor path, EDID ids: no identity' { Targets "$basic target=$edidOnly" } "=$edidOnly"
Check 'an empty monitor path, no EDID ids' { Targets "$basic target=$bare" } "=$bare"
Check 'no identity, detached' { Targets "$basic target=$bare detached" } "=$bare"
Check 'cloned, one without identity' { Targets "$basic target=$mon target=$bare" } "=$mon | $bare"
Check 'no identity without target_identity=none fails' {
  Targets "$basic target=0x69cc:7 monitor=`"`" edid=none" } '!output 0 target_identity= does not follow'
Check 'target_identity=none with a path fails' { Targets "$basic target=$mon target_identity=none" } '!output 0 target_identity= does not follow'
Check 'EDID ids, no path, without target_identity=none fails' {
  Targets "$basic target=0x69cc:7 monitor=`"`" edid=0x6342:0xcdd0" } '!output 0 target_identity= does not follow'
Check 'target_identity=none with a path and EDID ids fails' { Targets "$basic target=$mon2 target_identity=none" } '!output 0 target_identity= does not follow'
Check 'a target without edid= fails' { Targets "$basic target=0x69cc:7 monitor=`"x`"" } '!output 0 has a target= field not understood'
Check 'a half edid= fails' { Targets "$basic target=0x69cc:7 monitor=`"x`" edid=0x6342" } '!output 0 has a target= field not understood'
Check 'one target understood, one not, fails' {
  Targets "$basic target=$mon target=0x69cc:7 monitor=`"x`"" } '!output 0 has a target= field not understood'
Check 'output 0 of two' { Targets "$basic target=$mon; $out2" } "=$mon"
Check 'output 1 of two' { Targets "$basic target=$mon; $out2" 1 } '=0x1c3d4:4357 monitor="\\?\DISPLAY#PSCCDD0#1&2&UID4357#{x}" edid=0x6342:0xcdd0'
Check 'an output not listed fails' { Targets "$basic target=$mon" 1 } '!output 1 is not in'
Check 'no target field fails' { Targets $basic } '!output 0 has no target= field'
Check 'target=none and a target fails' { Targets "$basic target=none target=$mon" } '!output 0 has target=none and targets'
Check 'not a probe.outputs line fails' { Get-OutputTargets -Line (L 'probe.capture OK') -Index 0 } '!not a probe.outputs line'

# --- Test-DdaPinProbe.
function Pin([int]$code, [string[]]$lines) {
  $r = Test-DdaPinProbe -ExitCode $code -Output $lines
  switch ($r.Status) {
    'pinned' { return "pinned $($r.Target)" }
    'refused' { return "refused $($r.Targets)" + $(if ($r.Identity) { '' } else { ' target_identity=none' }) }
    default { return "$($r.Status) $($r.Reason)" }
  }
}
$outs1 = L "probe.outputs $basic target=$mon"
$open1 = L "probe.capture backend=dda adapter=`"Microsoft Basic Render Driver`" output=`"\\.\DISPLAY1`" index=0 outputs=1 luid=0x69cc rotation=0 target=$mon pinned"
$ok = L 'probe.capture OK size=1024x768 stride=4096'
Check 'one monitor: opened and pinned to it' { Pin 0 @($outs1, $open1, $ok) } "=pinned $mon"
Check 'one monitor: reopened, pinned both times' {
  Pin 0 @($outs1, $open1, (L 'probe.capture lost dda.acquire hr=0x887a0026 (access_lost); reopening'), $open1, $ok) } "=pinned $mon"
Check 'one monitor: exit 2 fails' {
  Pin 2 @($outs1, (L "probe.capture FAIL dda.no_output want=index 0 targets=1 have=$basic target=$mon")) } '!output 0 is on one monitor'
Check 'one monitor: not pinned fails' { Pin 0 @($outs1, ($open1 -replace ' pinned$', ''), $ok) } '!capture not pinned'
Check 'one monitor: pinned to another target fails' { Pin 0 @($outs1, ($open1 -replace '4352 monitor', '4353 monitor'), $ok) } '!capture not pinned'
Check 'one monitor: another index fails' { Pin 0 @($outs1, ($open1 -replace 'index=0', 'index=1'), $ok) } '!capture not pinned'
Check 'one monitor: on gdi fails' { Pin 0 @($outs1, (L 'probe.capture backend=gdi gdi primary captureblt=on'), $ok) } '!capture not pinned'
Check 'one monitor: no probe.capture OK fails' { Pin 0 @($outs1, $open1) } '!exit 0 with no probe.capture OK line'
Check 'one monitor: never opened fails' { Pin 0 @($outs1, $ok) } '!exit 0 with no probe.capture backend= line'
$outs0 = L "probe.outputs $basic target=none"
$fail0 = L "probe.capture FAIL dda.no_output want=index 0 targets=0 have=$basic target=none"
Check 'no monitor: refused with targets=0' { Pin 2 @($outs0, $fail0) } '=refused 0'
Check 'no monitor, monitors not read: refused with targets=0' {
  Pin 2 @($outs0, (L 'probe.outputs targets FAIL display_config.query err=5'), ($fail0 + ' display_config.query err=5')) } '=refused 0'
Check 'no monitor: opened fails' { Pin 0 @($outs0, $open1, $ok) } '!output 0 is on 0 monitors but the probe exit 0'
Check 'no monitor: exit 2 without targets=0 fails' {
  Pin 2 @($outs0, (L "probe.capture FAIL dda.no_output want=index 0 have=$basic target=none")) } "!no 'probe.capture FAIL dda.no_output want=index 0 targets=0 have='"
Check 'no monitor: exit 2 after it opened fails' { Pin 2 @($outs0, $open1, $fail0) } '!output 0 is on 0 monitors but capture opened'
$outs2 = L "probe.outputs $basic target=$mon target=$mon2"
Check 'two monitors (cloned): refused with targets=2' {
  Pin 2 @($outs2, (L "probe.capture FAIL dda.no_output want=index 0 targets=2 have=$basic target=$mon target=$mon2")) } '=refused 2'
Check 'two monitors (cloned): exit 3 fails' { Pin 3 @($outs2) } '!output 0 is on 2 monitors but the probe exit 3'
Check 'cloned, one without identity: refused with targets=2' {
  Pin 2 @((L "probe.outputs $basic target=$mon target=$bare"),
    (L "probe.capture FAIL dda.no_output want=index 0 targets=2 have=$basic target=$mon target=$bare")) } '=refused 2'
$outsE = L "probe.outputs $basic target=$edidOnly"
$openE = L "probe.capture backend=dda adapter=`"Microsoft Basic Render Driver`" output=`"\\.\DISPLAY1`" index=0 outputs=1 luid=0x69cc rotation=0 target=$edidOnly pinned"
$failE = L "probe.capture FAIL dda.no_output want=index 0 targets=1 target_identity=none have=$basic target=$edidOnly"
Check 'EDID ids, no path: refused with target_identity=none' { Pin 2 @($outsE, $failE) } '=refused 1 target_identity=none'
Check 'EDID ids, no path: opened fails' { Pin 0 @($outsE, $openE, $ok) } '!output 0 is on one target that names no monitor'
Check 'EDID ids, no path: exit 2 without target_identity=none fails' {
  Pin 2 @($outsE, (L "probe.capture FAIL dda.no_output want=index 0 targets=1 have=$basic target=$edidOnly")) } "!no 'probe.capture FAIL dda.no_output want=index 0 targets=1 target_identity=none have='"
Check 'EDID ids, no path: exit 2 after it opened fails' { Pin 2 @($outsE, $openE, $failE) } '!output 0 is on one target that names no monitor'
$outsM = L "probe.outputs $basic target=$mon2"
$openM = L "probe.capture backend=dda adapter=`"Microsoft Basic Render Driver`" output=`"\\.\DISPLAY1`" index=0 outputs=1 luid=0x69cc rotation=0 target=$mon2 pinned"
Check 'a path and EDID ids: opened and pinned to it' { Pin 0 @($outsM, $openM, $ok) } "=pinned $mon2"
$outsU = L "probe.outputs $basic target=$bare"
$failU = L "probe.capture FAIL dda.no_output want=index 0 targets=1 target_identity=none have=$basic target=$bare"
Check 'no identity: refused with target_identity=none' { Pin 2 @($outsU, $failU) } '=refused 1 target_identity=none'
Check 'no identity: opened fails' {
  Pin 0 @($outsU, ($openE -replace [regex]::Escape($edidOnly), $bare), $ok) } '!output 0 is on one target that names no monitor'
Check 'no identity: exit 2 without target_identity=none fails' {
  Pin 2 @($outsU, (L "probe.capture FAIL dda.no_output want=index 0 targets=1 have=$basic target=$bare")) } "!no 'probe.capture FAIL dda.no_output want=index 0 targets=1 target_identity=none have='"
Check 'no identity: exit 2 after it opened fails' { Pin 2 @($outsU, $openE, $failU) } '!output 0 is on one target that names no monitor'
Check 'no identity: exit 3 fails' { Pin 3 @($outsU) } '!output 0 is on one target that names no monitor'
Check 'no outputs at all: skipped' {
  Pin 2 @((L 'probe.outputs none'), (L 'probe.capture FAIL dda.no_output want=index 0 have=none')) } '=skip dda.no_output want=index 0 have=none'
Check 'DDA unsupported: skipped' {
  Pin 2 @($outs1, (L "probe.capture FAIL $dup")) } "=skip $dup"
Check 'no probe.outputs line fails' { Pin 0 @($open1, $ok) } '!0 probe.outputs lines listing outputs'
Check 'probe.outputs FAIL fails' { Pin 2 @((L 'probe.outputs FAIL dda.factory hr=0x80004005'), (L 'probe.capture FAIL dda.factory hr=0x80004005')) } '!0 probe.outputs lines listing outputs'
Check 'crash with no log fails' { Pin -1073741819 $null } '!0 probe.outputs lines listing outputs'

Write-Host "tests $count, pass $($count - $failed), fail $failed"
if ($failed -ne 0) { exit 1 }
