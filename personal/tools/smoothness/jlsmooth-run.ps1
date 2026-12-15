<#
.SYNOPSIS
  Runs jlsmooth.ps1 in the interactive session (for use over ssh).

.DESCRIPTION
  Over ssh a command runs in a session that has no screen, so Desktop
  Duplication and SendInput do not work there. This script writes the
  parameters to <Root>\<Run>\task\<stamp>.json, registers the scheduled task
  JLSmoothProbe for the current user (interactive logon, highest run level)
  that runs jlsmooth.ps1 -ArgsFile <that file>, starts it, prints the probe's
  log as it grows and exits with the probe's exit code.

  The user must be logged on at the screen (console or a session attached to
  the console). The task stays registered after the run (it is re-registered
  with -Force each time); it never starts on its own.

  Takes the same parameters as jlsmooth.ps1, plus -TaskTimeoutMin.
  Exit code: the probe's (0 ok, 1 check failed, 2 error); 3 the task did not
  start or did not finish in time.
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
if (-not $Root) { $Root = Split-Path -Parent $PSScriptRoot }
if (-not $Run) { $Run = 'run-' + (Get-Date -Format 'yyyyMMdd-HHmm') }
$taskDir = Join-Path (Join-Path $Root $Run) 'task'
New-Item -ItemType Directory -Force -Path $taskDir | Out-Null
$stamp = (Get-Date -Format 'HHmmss-fff') + '-' + $Mode
$argsPath = Join-Path $taskDir ($stamp + '.json')
$logPath = Join-Path $taskDir ($stamp + '.log')
$donePath = Join-Path $taskDir ($stamp + '.done')

# Every parameter of this script that jlsmooth.ps1 also has, with its value
# (given or default), plus the fixed Run and Root.
$h = [ordered]@{}
foreach ($name in (Get-Command $probe).Parameters.Keys) {
    if (@('ArgsFile', 'LogFile', 'DoneFile') -contains $name) { continue }
    $v = Get-Variable -Name $name -Scope Script -ErrorAction SilentlyContinue
    if ($v) { $h[$name] = $v.Value }
}
$h['Run'] = $Run
$h['Root'] = $Root
$h['LogFile'] = $logPath
$h['DoneFile'] = $donePath
[System.IO.File]::WriteAllText($argsPath, ($h | ConvertTo-Json), (New-Object System.Text.UTF8Encoding($false)))

$ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$arg = '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "' + $probe + '" -ArgsFile "' + $argsPath + '"'
$user = $env:USERDOMAIN + '\' + $env:USERNAME
$action = New-ScheduledTaskAction -Execute $ps -Argument $arg -WorkingDirectory $PSScriptRoot
$principal = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Highest
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -MultipleInstances IgnoreNew `
    -ExecutionTimeLimit (New-TimeSpan -Minutes ([math]::Ceiling($TaskTimeoutMin)))
Register-ScheduledTask -TaskName $TaskName -Action $action -Principal $principal -Settings $settings -Force | Out-Null
Write-Host ('task ' + $TaskName + ' as ' + $user + ': ' + $Mode + ', log ' + $logPath)
Start-ScheduledTask -TaskName $TaskName

$shown = 0
function Show-NewLog {
    if (-not (Test-Path -LiteralPath $logPath)) { return }
    $lines = @(Get-Content -LiteralPath $logPath)
    for ($i = $script:shown; $i -lt $lines.Count; $i++) { Write-Host $lines[$i] }
    $script:shown = $lines.Count
}

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$code = 3
while ($true) {
    Start-Sleep -Milliseconds 500
    Show-NewLog
    if (Test-Path -LiteralPath $donePath) {
        Start-Sleep -Milliseconds 300
        Show-NewLog
        $code = [int]([System.IO.File]::ReadAllText($donePath).Trim())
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
