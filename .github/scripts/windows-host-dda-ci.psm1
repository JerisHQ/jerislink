# What windows-host.yml decides from JerisLinkHost's exit code and log
# (2026-11-30, review of #86 r2). The workflow runs the host and passes the
# exit code and the lines it printed; these functions only decide, so
# windows-host-dda-ci.test.ps1 can run every rule without Windows.
#
# A DDA step is skipped only when the host says DDA cannot run on this
# runner: exit 2 (capture failed), capture never opened (no bench.start,
# probe.capture backend= or probe.capture OK line), and exactly one
# bench.capture / probe.capture FAIL line, which is one of:
# - dda.no_output, with DXGI listing no output at all ("have=none" when
#   --capture-output named one), maybe followed by why the monitors could
#   not be read (display_config.query / display_config.name err=N)
# - dda.device or dda.duplicate hr=0x887a0004 (unsupported)
# - dda.duplicate hr=0x80070005 (access_denied): no access to the desktop
# - dda.duplicate hr=0x887a0028 (session_disconnected): no console session
# Any other non-zero exit fails the step: an encoder or frame failure, a
# capture lost after it opened, any other DDA error, or no log.

Set-StrictMode -Version Latest

# "2026-11-29 16:23:42.178 ": logf's local time stamp.
$LogStamp = '^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3} '

$UnsupportedPatterns = @(
  '^dda\.no_output( want=(index \d+|[^ ]+) have=none)?( display_config\.(query|name) err=\d+)?$'
  '^dda\.(device|duplicate) hr=0x887a0004 \(unsupported\)$'
  '^dda\.duplicate hr=0x80070005 \(access_denied\)$'
  '^dda\.duplicate hr=0x887a0028 \(session_disconnected\)$'
)

# The lines of one run, without nulls: & exe gives $null for no output and a
# string for one line.
function Get-LogLines {
  param([AllowNull()][AllowEmptyCollection()][string[]]$Output)
  if ($null -eq $Output) { return ,@() }
  return ,@($Output | Where-Object { $null -ne $_ })
}

# Why DDA cannot run here, or $null when the run did not say so.
function Get-DdaUnsupportedReason {
  param(
    [Parameter(Mandatory)][int]$ExitCode,
    [AllowNull()][AllowEmptyCollection()][string[]]$Output
  )
  if ($ExitCode -ne 2) { return $null }
  $lines = Get-LogLines $Output
  $opened = @($lines | Where-Object {
      $_ -match "$LogStamp(bench\.start |probe\.capture backend=|probe\.capture OK)" })
  if ($opened.Count -ne 0) { return $null }
  $fails = @($lines | Where-Object { $_ -match "$LogStamp(bench|probe)\.capture FAIL " })
  if ($fails.Count -ne 1) { return $null }
  if ($fails[0] -notmatch "$LogStamp(bench|probe)\.capture FAIL (.+)$") { return $null }
  $error1 = $Matches[2]
  foreach ($p in $UnsupportedPatterns) {
    if ($error1 -cmatch $p) { return $error1 }
  }
  return $null
}

# The "Capture thread stops at once" step for one backend: Status ok (Ms) or
# skip (Reason, DDA only); throws on anything else.
function Test-BenchStop {
  param(
    [Parameter(Mandatory)][ValidateSet('gdi', 'dda')][string]$Backend,
    [Parameter(Mandatory)][int]$ExitCode,
    [AllowNull()][AllowEmptyCollection()][string[]]$Output,
    [double]$LimitMs = 250
  )
  $lines = Get-LogLines $Output
  if ($ExitCode -ne 0) {
    $reason = if ($Backend -eq 'dda') { Get-DdaUnsupportedReason -ExitCode $ExitCode -Output $lines } else { $null }
    if ($null -ne $reason) { return @{ Status = 'skip'; Reason = $reason } }
    throw "video bench --capture $Backend --fps 1 exit $ExitCode (2 capture, 3 encoder, 4 no frame)"
  }
  $start = @($lines | Where-Object { $_ -match "${LogStamp}bench\.start backend=$Backend " })
  if ($start.Count -ne 1) { throw "$Backend exit 0 with $($start.Count) bench.start backend=$Backend lines, want 1" }
  $stop = @($lines | Where-Object { $_ -match "${LogStamp}bench\.stop pipeline=threaded " })
  if ($stop.Count -ne 1) { throw "$Backend exit 0 with $($stop.Count) bench.stop lines, want 1" }
  if ($stop[0] -notmatch "bench\.stop pipeline=threaded backend=$Backend fps=\d+ stop_ms=([0-9]+(\.[0-9]+)?)$") {
    throw "$Backend bench.stop line not understood: $($stop[0])"
  }
  $ms = [double]$Matches[1]
  if ($ms -ge $LimitMs) { throw "$Backend stop() took $ms ms at --fps 1 (before the fix: up to the 1 s pacing wait)" }
  return @{ Status = 'ok'; Ms = $ms }
}

# The monitors output $Index is shown on, from a probe.outputs line, as
# '0x69cc:4357 monitor="..." edid=none' one each, ending in
# ' target_identity=none' when the target names no monitor (no device path,
# no EDID ids; review of #86 r3); none for target=none. Throws on a target=
# field it does not understand or one whose target_identity= does not
# follow from it.
function Get-OutputTargets {
  param(
    [Parameter(Mandatory)][string]$Line,
    [Parameter(Mandatory)][int]$Index
  )
  if ($Line -notmatch "${LogStamp}probe\.outputs (.+)$") { throw "not a probe.outputs line: $Line" }
  $seg = @($Matches[1] -split '; (?=\d+=)' | Where-Object { $_.StartsWith("$Index=") })
  if ($seg.Count -ne 1) { throw "output $Index is not in: $Line" }
  $targets = @([regex]::Matches($seg[0],
      ' target=(0x[0-9a-f]+:\d+ monitor="[^"]*" edid=(?:none|0x[0-9a-f]+:0x[0-9a-f]+)(?: target_identity=none)?)(?= |$)') |
    ForEach-Object { $_.Groups[1].Value })
  $fields = [regex]::Matches($seg[0], ' target=(?!none( |$))').Count
  if ($fields -ne $targets.Count) { throw "output $Index has a target= field not understood: $($seg[0])" }
  foreach ($t in $targets) {
    if ($t.Contains(' monitor="" edid=none') -ne $t.EndsWith(' target_identity=none')) {
      throw "output $Index target_identity= does not follow from the target: $t"
    }
  }
  $none = $seg[0] -match ' target=none( |$)'
  if ($none -and $targets.Count -ne 0) { throw "output $Index has target=none and targets: $($seg[0])" }
  if (-not $none -and $targets.Count -eq 0) { throw "output $Index has no target= field: $($seg[0])" }
  return ,$targets
}

# The "DDA output pinned to its monitor" step, --probe --capture dda
# --capture-output 0: output 0 shown on one monitor that its target
# identifies (a device path or EDID ids) opens and is pinned to it; on
# none or several (cloned) it is refused with targets=N, on one whose
# target names no monitor with targets=1 target_identity=none. Status
# pinned (Target), refused (Targets, Identity: $false for that last case)
# or skip (Reason); throws on anything else.
function Test-DdaPinProbe {
  param(
    [Parameter(Mandatory)][int]$ExitCode,
    [AllowNull()][AllowEmptyCollection()][string[]]$Output
  )
  $lines = Get-LogLines $Output
  $reason = Get-DdaUnsupportedReason -ExitCode $ExitCode -Output $lines
  if ($null -ne $reason) { return @{ Status = 'skip'; Reason = $reason } }
  $outs = @($lines | Where-Object { $_ -match "${LogStamp}probe\.outputs \d+=" })
  if ($outs.Count -ne 1) { throw "$($outs.Count) probe.outputs lines listing outputs, want 1 (exit $ExitCode)" }
  $targets = Get-OutputTargets -Line $outs[0] -Index 0
  $opened = @($lines | Where-Object { $_ -match "${LogStamp}probe\.capture backend=" })
  $unnamed = $targets.Count -eq 1 -and $targets[0].EndsWith(' target_identity=none')
  if ($targets.Count -eq 1 -and -not $unnamed) {
    $t = $targets[0]
    if ($ExitCode -ne 0) { throw "output 0 is on one monitor ($t) but the probe exit $ExitCode, want 0" }
    if ($opened.Count -lt 1) { throw "exit 0 with no probe.capture backend= line" }
    foreach ($o in $opened) {
      if (-not $o.Contains('probe.capture backend=dda ') -or -not $o.Contains(' index=0 ') -or
          -not $o.EndsWith(" target=$t pinned")) {
        throw "capture not pinned to output 0 on $t`: $o"
      }
    }
    if (@($lines | Where-Object { $_ -match "${LogStamp}probe\.capture OK " }).Count -ne 1) {
      throw "exit 0 with no probe.capture OK line"
    }
    return @{ Status = 'pinned'; Target = $t }
  }
  $on = if ($unnamed) { "one target that names no monitor ($($targets[0]))" } else { "$($targets.Count) monitors" }
  if ($ExitCode -ne 2) { throw "output 0 is on $on but the probe exit $ExitCode, want 2 (refused)" }
  if ($opened.Count -ne 0) { throw "output 0 is on $on but capture opened: $($opened[0])" }
  $why = if ($unnamed) { ' target_identity=none' } else { '' }
  $want = "probe.capture FAIL dda.no_output want=index 0 targets=$($targets.Count)$why have="
  if (@($lines | Where-Object { $_.Contains($want) }).Count -ne 1) { throw "no '$want' line" }
  return @{ Status = 'refused'; Targets = $targets.Count; Identity = -not $unnamed }
}

Export-ModuleMember -Function Get-DdaUnsupportedReason, Test-BenchStop, Get-OutputTargets, Test-DdaPinProbe
