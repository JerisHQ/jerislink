<#
.SYNOPSIS
  Runs jlsmooth.ps1 in the interactive session (for use over ssh).

.DESCRIPTION
  Over ssh a command runs in a session that has no screen, so Desktop
  Duplication and SendInput do not work there. This script writes the
  parameters to <Root>\<Run>-runner\<stamp>.json, registers the scheduled
  task JLSmoothProbe for the current user (interactive logon, run level
  Limited: the task never asks for elevation; see the README for the
  accounts that Windows still runs elevated) that runs
  jlsmooth.ps1 -ArgsFile <that file>, starts it, prints the probe's log as it
  grows and exits with the probe's exit code.

  Folders of a run:
    <Root>\<Run>-runner  this script's own files: the arguments file, the
                         end file and the outage CSV. The probe may only
                         read them.
    <Root>\<Run>         the probe's results; <Run>\task has its log, done
                         file and ready file. This script only reads them, as
                         data (the exit code, the app and session the probe
                         reports, the copy of the outage CSV).

  Elevated (needed for -Mode outage, which adds firewall rules), this script
  writes only where admins alone can write. Before it makes anything it
  checks that only SYSTEM, Administrators and TrustedInstaller can change or
  swap this script, jlsmooth-guard.ps1, jlsmooth-outage.ps1 (outage) and
  -Root, with every folder above them, and stops otherwise; -Root must
  exist, and no junction or link may be at it or above it, up to the drive
  root. It always checks jlsmooth.ps1 too (it reads its parameters, which
  parses the file). It makes both folders with owner Administrators. Where Windows runs
  the probe with a filtered token (UAC on; for the built-in Administrator,
  RID 500, only with FilterAdministratorToken 1) the user gets Modify on
  <Run> and read on <Run>-runner. Where it runs the probe elevated even at
  run level Limited, <Run> stays admin-only too, the probe's own files must
  be admin-only (checked here and again by the probe, which exits 4
  otherwise) and so must -Viewer, -Page and -Edge when given.

  -Run must name one plain folder right under -Root: letters, digits, dots,
  dashes and underscores, not ending in -runner or a dot, not a device name
  such as CON or NUL. Elevated, New-JlsRunFolders (jlsmooth-guard.ps1) then
  checks what is there already before it makes anything or changes any
  permission: a junction, link, file or folder of another owner in place of
  a run folder, a runner folder others may change, a junction or link
  anywhere in the runner folder (also an old one that has the expected
  rules), and a junction or link inside a run folder whose permissions it
  is about to change all stop the run with nothing changed.

  Elevated, every file this script writes (the arguments file, the end
  file, the outage CSV) is written whole through a new tmp file of its own
  and checked on the way, under -Root, before each step (Write-JlsFile in
  jlsmooth-guard.ps1); it reads the probe's log, done file, ready file and
  copy of the outage CSV through Read-JlsDataFile: one handle, opened below
  -Root without following a junction or link, checked and read with a size
  cap. Modules load only from the system module folder ($PSHOME\Modules),
  never from a folder on PSModulePath the user may change, and every
  Add-Type compile runs in -Root, not in %TMP%. The system folder and the
  account name come from Windows, not from the environment. Start the
  elevated PowerShell with -NoProfile (a profile runs before this script;
  see the README).

  -Mode outage needs -App jerislink or parsec: this script binds the outage
  set to that app and to the console session, which it checks itself (an
  active session of the current user at the screen). The probe's
  <stamp>.ready file only says that the probe is ready; if the app or the
  session in it differs, no rule is added. The program is that app's
  running process in that session. This script rewrites <A|B>-outage.csv in
  <Run>-runner after each outage and writes <stamp>.end (code, program,
  note) when done (the CSV holds the header only from before the probe
  starts, so no row of an earlier call of the run is read again); the
  probe keeps a copy of the CSV in <Run>, and this
  script checks that the copy has the same bytes. It runs no further outage
  once the probe has ended (the probe stops at the first outage that did
  not freeze the picture), after a block that did not happen, or after a
  rule was left.

  The user must be logged on at the screen (console or a session attached to
  the console). The task stays registered after the run (it is re-registered
  with -Force each time); it never starts on its own.

  Takes the same parameters as jlsmooth.ps1, plus -TaskTimeoutMin.
  Exit code: the probe's (0 ok, 1 check failed, 2 error); 2 also when this
  script stops before the run; 3 the task did not start or did not finish in
  time; 4 the probe refused to run elevated. For outage at least 1 when a
  block did not happen or the probe's copy of the outage CSV differs, and 2
  when a rule was left or the outage set failed.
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

# Modules load only from the system module folder: elevated, a module from
# a folder on PSModulePath the user may change (Documents\WindowsPowerShell\
# Modules comes first there) would run as admin the first time a command it
# exports is used. Before any command that loads a module.
$env:PSModulePath = [System.IO.Path]::Combine($PSHOME, 'Modules')
$ErrorActionPreference = 'Stop'
$TaskName = 'JLSmoothProbe'
$probe = Join-Path $PSScriptRoot 'jlsmooth.ps1'
$guardScript = Join-Path $PSScriptRoot 'jlsmooth-guard.ps1'
$outageScript = Join-Path $PSScriptRoot 'jlsmooth-outage.ps1'
$Inv = [System.Globalization.CultureInfo]::InvariantCulture
if (-not $Root) { $Root = Split-Path -Parent $PSScriptRoot }
if (-not $Run) { $Run = 'run-' + (Get-Date -Format 'yyyyMMdd-HHmm') }
$runDir = Join-Path $Root $Run
$runnerDir = Join-Path $Root ($Run + '-runner')
$taskDir = Join-Path $runDir 'task'

# Who may change a path, and the run folders.
. $guardScript

# -Run names one plain folder right under -Root that is not a runner folder
# (another run's <Run>-runner would get the probe's grants), checked before
# anything is made.
$nameBad = @(Get-JlsRunNameProblems -Root $Root -Run $Run)
if ($nameBad.Count -gt 0) { Write-Host ('refused: -Run must name one plain folder right under -Root that is not a runner folder: ' + ($nameBad -join '; ')); exit 2 }
# -Set is one plain name by the same rule (the probe builds its file names
# from it, and refuses it too), checked before anything is made.
if ($Set) {
    $setBad = @(Get-JlsNameProblems -Name $Set -What '-Set')
    if ($setBad.Count -gt 0) { Write-Host ('refused: -Set must be one plain name: ' + ($setBad -join '; ')); exit 2 }
}

$outage = ($Mode -eq 'outage')
$letter = ''
if ($outage) {
    # The app is bound here, from -App; the probe cannot change it.
    if (@('jerislink', 'parsec') -cnotcontains $App) { Write-Host 'outage needs -App jerislink or parsec (this script binds the outage set to that app)'; exit 2 }
    $letter = $(if ($App -eq 'jerislink') { 'A' } else { 'B' })
    if (-not (Test-JlsElevated)) { Write-Host 'outage needs this script elevated (it adds the firewall rules; the probe task has run level Limited)'; exit 2 }
    $durs = @($Durations.Split(',') | Where-Object { $_.Trim() } | ForEach-Object { [double]::Parse($_.Trim(), $Inv) })
    if ($durs.Count -eq 0) { Write-Host 'outage needs -Durations'; exit 2 }
    if ($GapSeconds -lt 3) { Write-Host '-GapSeconds must be at least 3 (the probe checks each outage 1 s after it ends)'; exit 2 }
}

# Elevated, every mode: this script must not run, read or write anything
# others could change or swap. This catches a wrong layout before anything
# is made; it cannot undo a script someone else already changed (that code
# has run by now), so the layout itself is what keeps the scripts safe.
$elev = Test-JlsElevated
$probeElevated = $false
if ($elev) {
    if (-not (Test-Path -LiteralPath $Root -PathType Container)) { Write-Host ('-Root ' + $Root + ' does not exist; elevated, this script makes no folder above the run (README, Elevation)'); exit 2 }
    # Whether Windows runs the probe elevated even at run level Limited.
    $probeElevated = Test-JlsFullTokenAccount
    # jlsmooth.ps1 always: this script parses it for its parameters.
    $files = @($PSCommandPath, $guardScript, $probe)
    if ($outage) { $files += $outageScript }
    if ($probeElevated) {
        $files += @($JlsProbeFiles | ForEach-Object { Join-Path $PSScriptRoot $_ })
        foreach ($f in @($Viewer, $Page, $Edge)) { if ($f) { $files += $f } }
    }
    $report = New-Object System.Collections.Generic.List[string]
    foreach ($p in @($files | Select-Object -Unique)) {
        $bad = @(Get-JlsPathProblems -Files @($p))
        if ($bad.Count -eq 0) { continue }
        $report.Add('  ' + $p + ':')
        foreach ($l in $bad) { $report.Add('    ' + $l) }
    }
    $bad = @(Get-JlsPathProblems -Dirs @($Root))
    if ($bad.Count -gt 0) {
        $report.Add('  ' + $Root + ':')
        foreach ($l in $bad) { $report.Add('    ' + $l) }
    }
    if ($report.Count -gt 0) {
        Write-Host 'refused: this script runs elevated, and others can change or swap what it runs, reads or writes; put the tools and -Root where only admins can change them, with no folder above them that others may delete or rename (README, Elevation):'
        foreach ($l in $report) { Write-Host $l }
        exit 2
    }
}

# This account, from its token (not from USERNAME / USERDOMAIN, which the
# caller sets).
$meName = [Security.Principal.WindowsIdentity]::GetCurrent().Name
$cut = $meName.IndexOf('\')
$meDomain = $(if ($cut -ge 0) { $meName.Substring(0, $cut) } else { '' })
$meUser = $meName.Substring($cut + 1)

# Outage: the session is bound here too, the console session of this user.
$om = $null
$consoleId = -1
if ($outage) {
    $om = New-Module -Name jlsmooth-outage -ScriptBlock { param($path) . $path } -ArgumentList $outageScript
    # The helper compiles in -Root (checked above), not in %TMP%.
    $c = $null
    try { $c = & $om { param($t) Get-JlsConsoleSession -TempDir $t } $Root }
    catch { Write-Host ('refused: ' + $_.Exception.Message); exit 2 }
    $why = [string](& $om { param($s, $u, $d) Get-JlsConsoleProblem -Session $s -User $u -Domain $d } $c $meUser $meDomain)
    if ($why) { Write-Host ('outage: ' + $why + '. The probe must run at the screen as ' + $meName + ': log on at the console, or attach this session to the console (README, Use), then run again'); exit 2 }
    $consoleId = [int]$c.Id
    Write-Host ('console session ' + $consoleId + ' (' + $c.Domain + '\' + $c.User + '), app ' + $App)
}

# The run folders. Elevated, both admin-only (owner Administrators); the
# probe may read <Run>-runner and, with a filtered token, modify <Run>.
$me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
if ($elev) {
    $folders = $null
    try { $folders = New-JlsRunFolders -Root $Root -Run $Run -ProbeSid $me -ProbeElevated $probeElevated }
    catch { Write-Host ('refused: ' + $_.Exception.Message); exit 2 }
    if (@($folders.Problems).Count -gt 0) {
        Write-Host 'refused: others can change or swap the run folders (README, Elevation):'
        foreach ($l in $folders.Problems) { Write-Host ('  ' + $l) }
        exit 2
    }
    Write-Host ('run folders ' + $runDir + ' and ' + $runnerDir + '; the probe runs ' + $(if ($probeElevated) { 'elevated (this account gets its full token at run level Limited): both admin-only' } else { 'with a filtered token: it may modify ' + $runDir }))
}
else {
    foreach ($d in @($runDir, $runnerDir)) { New-Item -ItemType Directory -Force -Path $d | Out-Null }
}

$stamp = (Get-Date -Format 'HHmmss-fff') + '-' + $Mode
# This script's files: only in <Run>-runner.
$argsPath = Join-Path $runnerDir ($stamp + '.json')
$endPath = Join-Path $runnerDir ($stamp + '.end')
$outageCsv = $(if ($outage) { Join-Path $runnerDir ($letter + '-outage.csv') } else { '' })
# The probe's files: in <Run>\task (the probe makes the folder).
$logPath = Join-Path $taskDir ($stamp + '.log')
$donePath = Join-Path $taskDir ($stamp + '.done')
$readyPath = Join-Path $taskDir ($stamp + '.ready')

# Every parameter of this script that jlsmooth.ps1 also has, with its value
# (given or default), plus the fixed Run and Root.
$h = [ordered]@{}
foreach ($name in (Get-Command $probe).Parameters.Keys) {
    if (@('ArgsFile', 'LogFile', 'DoneFile', 'ReadyFile', 'EndFile', 'OutageFile') -contains $name) { continue }
    $v = Get-Variable -Name $name -Scope Script -ErrorAction SilentlyContinue
    if ($v) { $h[$name] = $v.Value }
}
$h['Run'] = $Run
$h['Root'] = $Root
$h['LogFile'] = $logPath
$h['DoneFile'] = $donePath
if ($outage) { $h['ReadyFile'] = $readyPath; $h['EndFile'] = $endPath; $h['OutageFile'] = $outageCsv }
# Elevated, checked on the way under -Root before each step.
$base = $(if ($elev) { $Root } else { '' })
try { Write-JlsFile -Path $argsPath -Text ($h | ConvertTo-Json) -Base $base -Owner $me }
catch { Write-Host ('refused: ' + $_.Exception.Message); exit 2 }
if ($elev) { Set-JlsAdminOwner -Path $argsPath }
# Outage: the outage CSV holds the header only before the probe task starts
# (jlsmooth-outage.ps1 Reset-JlsOutageCsv), so no row of an earlier call of
# this run is checked again.
if ($outage) {
    try { & $om { param($p, $b, $o) Reset-JlsOutageCsv -CsvPath $p -Base $b -Owner $o } $outageCsv $base $me }
    catch { Write-Host ('refused: ' + $_.Exception.Message); exit 2 }
}

# From the system folder Windows reports, not from SystemRoot (the caller
# sets that).
$ps = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
$arg = '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "' + $probe + '" -ArgsFile "' + $argsPath + '"'
$user = $meName
$action = New-ScheduledTaskAction -Execute $ps -Argument $arg -WorkingDirectory $PSScriptRoot
$principal = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -MultipleInstances IgnoreNew `
    -ExecutionTimeLimit (New-TimeSpan -Minutes ([math]::Ceiling($TaskTimeoutMin)))
Register-ScheduledTask -TaskName $TaskName -Action $action -Principal $principal -Settings $settings -Force | Out-Null
Write-Host ('task ' + $TaskName + ' as ' + $user + ' (run level Limited): ' + $Mode + ', log ' + $logPath)
$started = Get-Date
Start-ScheduledTask -TaskName $TaskName

$shown = 0
$logRefused = $false
# Elevated, a file the probe may change is read only through
# Read-JlsDataFile: one handle, opened step by step below -Root without
# following a junction or link, checked (a plain file with one name, the
# path asked for, at most -MaxBytes) and read through that same handle, so
# a swap after the check reads nothing else.
function Read-ProbeFile([string]$p, [int]$max) {
    if ($elev) { return , (Read-JlsDataFile -Path $p -Base $Root -MaxBytes $max) }
    try { return , ([System.IO.File]::ReadAllBytes($p)) }
    catch { throw (Get-JlsInnerException $_.Exception) }
}
# The probe log, complete lines only (at most 16 MB).
function Show-NewLog {
    if ($script:logRefused -or -not (Test-Path -LiteralPath $logPath)) { return }
    $bytes = $null
    try { $bytes = Read-ProbeFile $logPath 16777216 }
    catch {
        if ($_.Exception -is [System.IO.FileNotFoundException]) { return }
        Write-Host ('runner: not showing the probe log: ' + $_.Exception.Message); $script:logRefused = $true; return
    }
    $text = (New-Object System.Text.UTF8Encoding($false)).GetString($bytes)
    $end = $text.LastIndexOf("`n")
    if ($end -lt 0) { return }
    $lines = $text.Substring(0, $end).Split("`n")
    for ($i = $script:shown; $i -lt $lines.Length; $i++) { Write-Host $lines[$i].TrimEnd("`r").TrimStart([char]0xFEFF) }
    $script:shown = $lines.Length
}

# The outage set, once the probe says it is ready: for the app and console
# session bound above (jlsmooth-outage.ps1 Invoke-JlsRunnerOutages; it stops
# when the ready file names anything else). Always ends with the end file,
# which the probe waits for.
function Invoke-Outages {
    $backend = $null
    try { $backend = & $om { New-JlsFirewallBackend } }
    catch {
        $note = 'outage set failed: ' + $_.Exception.Message
        Write-Host ('runner: ' + $note)
        & $om { param($p, $t, $b, $o) Write-JlsFile -Path $p -Text $t -Base $b -Owner $o } $endPath ("code=2`nprogram=`nnote=" + $note.Replace("`r", ' ').Replace("`n", ' ') + "`n") $base $me
        return (New-Object psobject -Property @{ Code = 2; Done = 0; Note = $note; Program = '' })
    }
    $alive = { Show-NewLog; (-not (Test-Path -LiteralPath $donePath)) -and ([string](Get-ScheduledTask -TaskName $TaskName).State -eq 'Running') }
    $say = { param($m) Write-Host ('runner: ' + $m) }
    return (& $om { param($b, $a, $s, $r, $e, $c, $d, $g, $al, $l, $x, $o) Invoke-JlsRunnerOutages -Backend $b -App $a -SessionId $s -ReadyPath $r -EndPath $e -CsvPath $c -Durations $d -GapSeconds $g -Alive $al -Log $l -Base $x -Owner $o } $backend $App $consoleId $readyPath $endPath $outageCsv $durs $GapSeconds $alive $say $base $me)
}

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$code = 3
$sched = $null
while ($true) {
    Start-Sleep -Milliseconds 500
    Show-NewLog
    if ($outage -and -not $sched -and (Test-Path -LiteralPath $readyPath) -and -not (Test-Path -LiteralPath $donePath)) {
        try { $sched = Invoke-Outages }
        catch {
            # A file this script writes is a link or under one: stop.
            Write-Host ('runner: outage set refused: ' + $_.Exception.Message)
            Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
            $code = 2
            break
        }
        continue
    }
    if (Test-Path -LiteralPath $donePath) {
        Start-Sleep -Milliseconds 300
        Show-NewLog
        # The done file is only data: 0 to 4, anything else counts as 2.
        $doneBytes = $null
        try { $doneBytes = Read-ProbeFile $donePath 1024 }
        catch { Write-Host ('runner: done file refused: ' + $_.Exception.Message); $code = 2; break }
        $code = Read-JlsExitCode -Text ((New-Object System.Text.UTF8Encoding($false)).GetString($doneBytes))
        if ($outage) {
            if (-not $sched) { Write-Host 'runner: the probe ended before it was ready; no outage was run'; $code = [math]::Max($code, 2) }
            else {
                $code = [math]::Max($code, [int]$sched.Code)
                $why = [string](& $om { param($a, $b, $x) Test-JlsOutageCopy -RunnerCsv $a -ProbeCsv $b -Base $x } $outageCsv (Join-Path $runDir ($letter + '-outage.csv')) $base)
                if ($why) { Write-Host ('runner: ' + $why + '; this script''s copy is the record'); $code = [math]::Max($code, 1) }
            }
        }
        break
    }
    $t = Get-ScheduledTask -TaskName $TaskName
    if ($t.State -ne 'Running') {
        # An elevated probe that refuses (exit 4) writes nothing, not even
        # its log.
        $info = Get-ScheduledTaskInfo -TaskName $TaskName
        if ($info.LastRunTime -and $info.LastRunTime -ge $started.AddSeconds(-2) -and $info.LastTaskResult -eq 4 -and -not (Test-Path -LiteralPath $donePath)) {
            Write-Host 'the probe refused to run elevated: Windows gives this account its full token even at run level Limited, and others can change what the probe would read, run or write (README, Elevation)'
            $code = 4
            break
        }
    }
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
