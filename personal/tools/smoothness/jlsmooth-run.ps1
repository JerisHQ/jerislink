<#
.SYNOPSIS
  Runs jlsmooth.ps1 in the interactive session (for use over ssh).

.DESCRIPTION
  Over ssh a command runs in a session that has no screen, so Desktop
  Duplication and SendInput do not work there. This script writes the
  parameters to <Root>\<Run>\task\<stamp>.json, registers the scheduled task
  JLSmoothProbe for the current user (interactive logon, run level Limited:
  the task never asks for elevation; see the README for the accounts that
  Windows still runs elevated) that runs
  jlsmooth.ps1 -ArgsFile <that file>, starts it, prints the probe's log as it
  grows and exits with the probe's exit code.

  So that the probe can write its results without elevation, this script
  gives the current user Modify on <Root>\<Run> (inherited by what is
  created in it). It stops if <Root>\<Run> or its task folder is a junction
  or link.

  -Mode outage needs this script elevated, because the firewall work stays
  here and in the SYSTEM cleanup task (jlsmooth-outage.ps1); the probe only
  watches the picture. Before anything else it checks that only SYSTEM,
  Administrators and TrustedInstaller can change or swap this script,
  jlsmooth-outage.ps1 and -Root (and every folder above them), and stops
  otherwise; -Root must exist. Once the probe writes <stamp>.ready (its app and
  session), this script runs the outages for that app's program in that
  session, rewrites <A|B>-outage.csv after each one and writes <stamp>.end
  (code, program, note) when done. It runs no further outage once the probe
  has ended (the probe stops at the first outage that did not freeze the
  picture), after a block that did not happen, or after a rule was left.

  The user must be logged on at the screen (console or a session attached to
  the console). The task stays registered after the run (it is re-registered
  with -Force each time); it never starts on its own.

  Takes the same parameters as jlsmooth.ps1, plus -TaskTimeoutMin.
  Exit code: the probe's (0 ok, 1 check failed, 2 error); 3 the task did not
  start or did not finish in time. For outage at least 1 when a block did
  not happen and 2 when a rule was left or the outage set failed.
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
    [double]$TaskTimeoutMin = 30
)

$ErrorActionPreference = 'Stop'
$TaskName = 'JLSmoothProbe'
$probe = Join-Path $PSScriptRoot 'jlsmooth.ps1'
$Inv = [System.Globalization.CultureInfo]::InvariantCulture
if (-not $Root) { $Root = Split-Path -Parent $PSScriptRoot }
if (-not $Run) { $Run = 'run-' + (Get-Date -Format 'yyyyMMdd-HHmm') }
$runDir = Join-Path $Root $Run
$taskDir = Join-Path $runDir 'task'

# Outage: the firewall work is done here, so this script must be elevated.
$outage = $null
if ($Mode -eq 'outage') {
    $outage = New-Module -Name jlsmooth-outage -ScriptBlock { param($path) . $path } -ArgumentList (Join-Path $PSScriptRoot 'jlsmooth-outage.ps1')
    if (-not (& $outage { Test-JlsElevated })) { Write-Host 'outage needs this script elevated (it adds the firewall rules; the probe task has run level Limited)'; exit 2 }
    $durs = @($Durations.Split(',') | Where-Object { $_.Trim() } | ForEach-Object { [double]::Parse($_.Trim(), $Inv) })
    if ($durs.Count -eq 0) { Write-Host 'outage needs -Durations'; exit 2 }
    if ($GapSeconds -lt 3) { Write-Host '-GapSeconds must be at least 3 (the probe checks each outage 1 s after it ends)'; exit 2 }
    # Elevated, this script must not run or write anything others could
    # change or swap: its scripts and the run root, and every folder above.
    # This catches a wrong layout before the run starts; it cannot undo a
    # script someone else already changed (that code has run by now), so the
    # layout itself is what keeps the scripts safe.
    if (-not (Test-Path -LiteralPath $Root -PathType Container)) { Write-Host ('-Root ' + $Root + ' does not exist'); exit 2 }
    $bad = @(& $outage { param($s, $r) Get-JlsRunnerProblems -Scripts $s -Root $r } @($PSCommandPath, (Join-Path $PSScriptRoot 'jlsmooth-outage.ps1')) $Root)
    if ($bad.Count -gt 0) {
        Write-Host ('outage: others can change or swap what this elevated script runs or writes to; put the tools and -Root in folders only admins can change (and no folder above them that others may delete or rename):')
        foreach ($l in $bad) { Write-Host ('  ' + $l) }
        exit 2
    }
}

function Test-Reparse([string]$p) { return (([int](Get-Item -LiteralPath $p -Force).Attributes -band [int][System.IO.FileAttributes]::ReparsePoint) -ne 0) }
New-Item -ItemType Directory -Force -Path $runDir | Out-Null
if (Test-Reparse $runDir) { Write-Host ($runDir + ' is a junction or link; use a plain folder'); exit 2 }
# The probe runs with the user's normal rights: let it write in the run
# folder.
$me = [Security.Principal.WindowsIdentity]::GetCurrent().User
try {
    $dir = Get-Item -LiteralPath $runDir
    $acl = $dir.GetAccessControl([System.Security.AccessControl.AccessControlSections]::Access)
    $acl.AddAccessRule((New-Object System.Security.AccessControl.FileSystemAccessRule($me, 'Modify', 'ContainerInherit, ObjectInherit', 'None', 'Allow')))
    $dir.SetAccessControl($acl)
}
catch { Write-Host ('could not give ' + $env:USERNAME + ' Modify on ' + $runDir + ' (' + $_.Exception.Message + '); the probe may not be able to write there') }
New-Item -ItemType Directory -Force -Path $taskDir | Out-Null
if (Test-Reparse $taskDir) { Write-Host ($taskDir + ' is a junction or link; use a plain folder'); exit 2 }

$stamp = (Get-Date -Format 'HHmmss-fff') + '-' + $Mode
$argsPath = Join-Path $taskDir ($stamp + '.json')
$logPath = Join-Path $taskDir ($stamp + '.log')
$donePath = Join-Path $taskDir ($stamp + '.done')
$readyPath = Join-Path $taskDir ($stamp + '.ready')
$endPath = Join-Path $taskDir ($stamp + '.end')

# Every parameter of this script that jlsmooth.ps1 also has, with its value
# (given or default), plus the fixed Run and Root.
$h = [ordered]@{}
foreach ($name in (Get-Command $probe).Parameters.Keys) {
    if (@('ArgsFile', 'LogFile', 'DoneFile', 'ReadyFile', 'EndFile') -contains $name) { continue }
    $v = Get-Variable -Name $name -Scope Script -ErrorAction SilentlyContinue
    if ($v) { $h[$name] = $v.Value }
}
$h['Run'] = $Run
$h['Root'] = $Root
$h['LogFile'] = $logPath
$h['DoneFile'] = $donePath
if ($outage) { $h['ReadyFile'] = $readyPath; $h['EndFile'] = $endPath }
[System.IO.File]::WriteAllText($argsPath, ($h | ConvertTo-Json), (New-Object System.Text.UTF8Encoding($false)))

$ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$arg = '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "' + $probe + '" -ArgsFile "' + $argsPath + '"'
$user = $env:USERDOMAIN + '\' + $env:USERNAME
$action = New-ScheduledTaskAction -Execute $ps -Argument $arg -WorkingDirectory $PSScriptRoot
$principal = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -MultipleInstances IgnoreNew `
    -ExecutionTimeLimit (New-TimeSpan -Minutes ([math]::Ceiling($TaskTimeoutMin)))
Register-ScheduledTask -TaskName $TaskName -Action $action -Principal $principal -Settings $settings -Force | Out-Null
Write-Host ('task ' + $TaskName + ' as ' + $user + ' (run level Limited): ' + $Mode + ', log ' + $logPath)
Start-ScheduledTask -TaskName $TaskName

$shown = 0
function Show-NewLog {
    if (-not (Test-Path -LiteralPath $logPath)) { return }
    $lines = @(Get-Content -LiteralPath $logPath)
    for ($i = $script:shown; $i -lt $lines.Count; $i++) { Write-Host $lines[$i] }
    $script:shown = $lines.Count
}

# The outage set, once the probe is ready: app and session from the ready
# file (the app must be jerislink or parsec; the program is that app's
# running process in that session), the CSV path fixed here. Always ends
# with the end file, which the probe waits for.
function Invoke-Outages {
    $res = New-Object psobject -Property @{ Code = 2; Done = 0; Note = '' }
    $program = ''
    try {
        $j = [System.IO.File]::ReadAllText($readyPath) | ConvertFrom-Json
        $a = [string]$j.app
        $sid = [int]$j.session
        if (@('jerislink', 'parsec') -cnotcontains $a) { throw ('outage needs app jerislink or parsec, not ' + $a) }
        if ($sid -lt 1) { throw ('no interactive session (' + $sid + ')') }
        $program = & $outage { param($a, $s) Get-JlsAppProgram -App $a -SessionId $s } $a $sid
        $csv = Join-Path $runDir ($(if ($a -eq 'jerislink') { 'A' } else { 'B' }) + '-outage.csv')
        Write-Host ('runner: ' + $durs.Count + ' outages for ' + $program + ' (session ' + $sid + '), gap ' + $GapSeconds + ' s -> ' + $csv)
        $backend = & $outage { New-JlsFirewallBackend }
        $alive = { Show-NewLog; (-not (Test-Path -LiteralPath $donePath)) -and ([string](Get-ScheduledTask -TaskName $TaskName).State -eq 'Running') }
        $say = { param($m) Write-Host ('runner: ' + $m) }
        $res = & $outage { param($b, $a, $p, $d, $g, $c, $al, $l) Invoke-JlsOutageSchedule -Backend $b -App $a -Program $p -Durations $d -GapSeconds $g -CsvPath $c -Alive $al -Log $l } $backend $a $program $durs $GapSeconds $csv $alive $say
    }
    catch { $res.Code = 2; $res.Note = 'outage set failed: ' + $_.Exception.Message }
    if ($res.Note) { Write-Host ('runner: ' + $res.Note) }
    $text = 'code=' + $res.Code + "`nprogram=" + $program + "`nnote=" + ([string]$res.Note).Replace("`r", ' ').Replace("`n", ' ') + "`n"
    & $outage { param($p, $t) Write-JlsFile -Path $p -Text $t } $endPath $text
    return $res
}

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$code = 3
$sched = $null
while ($true) {
    Start-Sleep -Milliseconds 500
    Show-NewLog
    if ($outage -and -not $sched -and (Test-Path -LiteralPath $readyPath) -and -not (Test-Path -LiteralPath $donePath)) {
        $sched = Invoke-Outages
        continue
    }
    if (Test-Path -LiteralPath $donePath) {
        Start-Sleep -Milliseconds 300
        Show-NewLog
        $code = [int]([System.IO.File]::ReadAllText($donePath).Trim())
        if ($sched) { $code = [math]::Max($code, [int]$sched.Code) }
        break
    }
    $t = Get-ScheduledTask -TaskName $TaskName
    if ($sw.Elapsed.TotalSeconds -gt 30 -and $t.State -ne 'Running' -and -not (Test-Path -LiteralPath $logPath)) {
        $info = Get-ScheduledTaskInfo -TaskName $TaskName
        Write-Host ('the task did not start (state ' + $t.State + ', last result 0x' + ('{0:X}' -f $info.LastTaskResult) + '). Is ' + $user + ' logged on at the screen?')
        break
    }
    if ($t.State -ne 'Running' -and (Test-Path -LiteralPath $logPath) -and -not (Test-Path -LiteralPath $donePath)) {
        Start-Sleep -Seconds 2
        if (-not (Test-Path -LiteralPath $donePath)) {
            Show-NewLog
            $info = Get-ScheduledTaskInfo -TaskName $TaskName
            Write-Host ('the task ended without a result (last result 0x' + ('{0:X}' -f $info.LastTaskResult) + ')')
            break
        }
    }
    if ($sw.Elapsed.TotalMinutes -gt $TaskTimeoutMin + 1) {
        Write-Host ('no result after ' + $TaskTimeoutMin + ' min; stopping the task')
        Stop-ScheduledTask -TaskName $TaskName
        break
    }
}
Write-Host ('exit ' + $code)
exit $code
