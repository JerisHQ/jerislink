<#
.SYNOPSIS
  Cuts one app's UDP traffic for a few seconds with Windows Firewall rules,
  then removes the rules. Used by jlsmooth-run.ps1 -Mode outage (elevated);
  the probe, jlsmooth.ps1, runs at run level Limited and never loads this.

.DESCRIPTION
  Two rules, JLSMOOTH-<app>-in and JLSMOOTH-<app>-out, block UDP for the
  app's program path (group JLSMOOTH, all profiles). They are removed in a
  finally block, and before each outage a SYSTEM scheduled task
  (JLSmoothCleanup) is set to remove every JLSMOOTH rule 60 s later, so the
  rules cannot outlive a crash.

  The cleanup task runs only Windows PowerShell from System32 with a fixed
  inline command (-EncodedCommand); no file from this folder, so a user who
  can write here cannot get code run as SYSTEM. Before it is registered,
  powershell.exe must carry a valid Microsoft signature and neither it nor
  its folders may be writable by anyone but SYSTEM, Administrators and
  TrustedInstaller. After registering, the task is read back (SYSTEM, the
  one expected action, one trigger within the next minutes, enabled). If any
  of this fails, no firewall rule is added.

  Run as a script:
    jlsmooth-outage.ps1 -Program <exe> -App <name> -Seconds 1   one outage
    jlsmooth-outage.ps1 -Cleanup                               remove all JLSMOOTH rules;
                                                               then the JLSmoothCleanup task
                                                               only if no rule is left (else
                                                               it is kept and set again; exit 1)
    jlsmooth-outage.ps1 -List                                  list them
  Dot-source it (or load it with New-Module, as jlsmooth-run.ps1 does, so
  its parameters do not overwrite the caller's variables) to get
  New-JlsFirewallBackend, Invoke-JlsOutage, Invoke-JlsOutageSchedule,
  Invoke-JlsRunnerOutages, Invoke-JlsCleanup and the console and ready-file
  checks; it dot-sources jlsmooth-guard.ps1 (who may change a path). A
  backend is a hashtable of script blocks: AddRule, RemoveRule, ListRules,
  DeadMan, UnregisterDeadMan (tests use a fake).
  Needs an elevated session (rules and the SYSTEM task).

  Run as a script, it loads modules only from the system module folder
  ($PSHOME\Modules), never from a folder on PSModulePath the user may change
  (Documents\WindowsPowerShell\Modules comes first there). The elevated
  runner does the same before it loads this. With -Base, what the runner
  writes (the outage CSV, the end file) is checked on the way before each
  write (Write-JlsFile, jlsmooth-guard.ps1), and what it reads from the
  probe (the ready file, the probe's copy of the CSV) must be a plain file
  with no junction or link at it or above it.
#>
param(
    [string]$Program = '',
    [string]$App = 'app',
    [double]$Seconds = 1,
    [switch]$Cleanup,
    [switch]$List
)

# Run as a script (elevated, by hand), modules come only from the system
# module folder; loaded with New-Module or dot-sourced, the caller decides.
if ($MyInvocation.InvocationName -ne '.') { $env:PSModulePath = [System.IO.Path]::Combine($PSHOME, 'Modules') }

$JlsOutageGroup = 'JLSMOOTH'
$JlsCleanupTaskName = 'JLSmoothCleanup'
# From the system folder Windows reports, not from %SystemRoot%: an elevated
# process may have the user's environment.
$JlsPowerShell = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'

# Test-JlsAce, Get-JlsWriteProblems, Get-JlsRunnerProblems, Test-JlsElevated
# and the run-folder helpers: who may change what runs or is written.
. (Join-Path $PSScriptRoot 'jlsmooth-guard.ps1')

# The cleanup task's arguments: a fixed inline command that removes every
# rule of the group (up to 5 passes, as RemoveRule does).
function Get-JlsCleanupArguments {
    param([string]$Group = $JlsOutageGroup)
    if ($Group -notmatch '^[A-Za-z0-9_-]+$') { throw ('bad rule group name: ' + $Group) }
    $cmd = '$fw = New-Object -ComObject HNetCfg.FwPolicy2; for ($i = 0; $i -lt 5; $i++) { $n = @(foreach ($r in $fw.Rules) { if ($r.Grouping -eq ''' + $Group + ''') { $r.Name } }); if ($n.Count -eq 0) { break }; foreach ($x in $n) { $fw.Rules.Remove($x) } }'
    return ('-NoProfile -NonInteractive -EncodedCommand ' + [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($cmd)))
}

# Reads the registered cleanup task back. Returns 'ok', or what is wrong.
function Test-JlsCleanupTask {
    param([Parameter(Mandatory = $true)][string]$Arguments, [Parameter(Mandatory = $true)][datetime]$NotAfter)
    $t = Get-ScheduledTask -TaskName $JlsCleanupTaskName -TaskPath '\' -ErrorAction SilentlyContinue
    if (-not $t) { return 'not registered' }
    $why = New-Object System.Collections.Generic.List[string]
    if ($t.Principal.UserId -ne 'SYSTEM') { $why.Add('runs as ' + $t.Principal.UserId) }
    $acts = @($t.Actions)
    if ($acts.Count -ne 1) { $why.Add([string]$acts.Count + ' actions') }
    else {
        if ($acts[0].Execute -ne $JlsPowerShell) { $why.Add('runs ' + $acts[0].Execute) }
        if ($acts[0].Arguments -cne $Arguments) { $why.Add('other arguments') }
        if ($acts[0].WorkingDirectory) { $why.Add('working directory ' + $acts[0].WorkingDirectory) }
    }
    $trs = @($t.Triggers)
    if ($trs.Count -ne 1) { $why.Add([string]$trs.Count + ' triggers') }
    else {
        $at = [datetime]::MinValue
        $inv = [System.Globalization.CultureInfo]::InvariantCulture
        if (-not [datetime]::TryParse([string]$trs[0].StartBoundary, $inv, [System.Globalization.DateTimeStyles]::AssumeLocal, [ref]$at)) { $why.Add('trigger time unreadable') }
        elseif ($at -lt (Get-Date).AddSeconds(-5) -or $at -gt $NotAfter) { $why.Add('trigger at ' + $at.ToString('s')) }
        if ($trs[0].Enabled -eq $false) { $why.Add('trigger disabled') }
    }
    if ($t.Settings.Enabled -eq $false -or [string]$t.State -eq 'Disabled') { $why.Add('task disabled') }
    if ($why.Count -eq 0) { return 'ok' }
    return ($why -join ', ')
}

# The firewall through the HNetCfg COM API (adds and removes a rule in a
# few ms; the NetSecurity cmdlets take hundreds of ms, which would blur the
# block and unblock times).
function New-JlsFirewallBackend {
    param([string]$Group = $JlsOutageGroup)
    $b = @{ Group = $Group }
    # The helpers, for the DeadMan closure (it does not see this script's
    # functions once it is a closure).
    $ps = $JlsPowerShell
    $taskName = $JlsCleanupTaskName
    $cleanupArgs = Get-JlsCleanupArguments -Group $Group
    $writeProblems = ${function:Get-JlsWriteProblems}
    $testTask = ${function:Test-JlsCleanupTask}
    $b.AddRule = {
        param([string]$Name, [string]$Program, [string]$Direction)
        $fw = New-Object -ComObject HNetCfg.FwPolicy2
        $r = New-Object -ComObject HNetCfg.FWRule
        $r.Name = $Name
        $r.Description = 'jlsmooth outage test; removed after the outage'
        $r.ApplicationName = $Program
        $r.Protocol = 17                                  # UDP
        $r.Direction = $(if ($Direction -eq 'Inbound') { 1 } else { 2 })
        $r.Action = 0                                     # block
        $r.Grouping = $Group
        $r.Profiles = 0x7FFFFFFF                          # all
        $r.Enabled = $true
        $fw.Rules.Add($r)
    }.GetNewClosure()
    $b.RemoveRule = {
        param([string]$Name)
        $fw = New-Object -ComObject HNetCfg.FwPolicy2
        foreach ($i in 1..5) {
            $hit = $false
            foreach ($r in $fw.Rules) { if ($r.Name -eq $Name) { $hit = $true; break } }
            if (-not $hit) { break }
            $fw.Rules.Remove($Name)
        }
    }.GetNewClosure()
    $b.ListRules = {
        $fw = New-Object -ComObject HNetCfg.FwPolicy2
        foreach ($r in $fw.Rules) { if ($r.Grouping -eq $Group) { $r.Name } }
    }.GetNewClosure()
    # Registers the cleanup task and reads it back. Returns 'ok', or why
    # not (then the caller adds no rule).
    $b.DeadMan = {
        param([int]$AfterSeconds)
        $sig = Get-AuthenticodeSignature -FilePath $ps
        if ([string]$sig.Status -ne 'Valid' -or -not $sig.SignerCertificate -or $sig.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') {
            return ('powershell.exe signature: ' + $sig.Status + ' ' + $sig.StatusMessage)
        }
        $bad = @(& $writeProblems $ps)
        if ($bad.Count -gt 0) { return ('others can change powershell.exe: ' + ($bad -join '; ')) }
        $action = New-ScheduledTaskAction -Execute $ps -Argument $cleanupArgs
        $trigger = New-ScheduledTaskTrigger -Once -At ((Get-Date).AddSeconds($AfterSeconds))
        $principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
        $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable
        Register-ScheduledTask -TaskName $taskName -TaskPath '\' -Action $action -Trigger $trigger -Principal $principal -Settings $settings -Force | Out-Null
        return (& $testTask -Arguments $cleanupArgs -NotAfter ((Get-Date).AddSeconds($AfterSeconds + 120)))
    }.GetNewClosure()
    $b.UnregisterDeadMan = {
        if (Get-ScheduledTask -TaskName $taskName -TaskPath '\' -ErrorAction SilentlyContinue) {
            Unregister-ScheduledTask -TaskName $taskName -TaskPath '\' -Confirm:$false
        }
    }.GetNewClosure()
    return $b
}

# -Cleanup: removes every JLSMOOTH rule. The cleanup task is removed only
# when no rule is left; otherwise it is kept and set to run again
# (DeadMan), so SYSTEM still removes the rules if nobody looks again.
# Returns RulesLeft, TaskRemoved and a Note.
function Invoke-JlsCleanup {
    param([Parameter(Mandatory = $true)][hashtable]$Backend)
    $notes = New-Object System.Collections.Generic.List[string]
    foreach ($n in @(& $Backend.ListRules)) {
        try { & $Backend.RemoveRule $n | Out-Null } catch { $notes.Add('remove ' + $n + ' failed: ' + $_.Exception.Message) }
    }
    $left = @(& $Backend.ListRules)
    $res = New-Object psobject -Property @{ RulesLeft = $left.Count; TaskRemoved = $false; Note = '' }
    if ($left.Count -eq 0) {
        & $Backend.UnregisterDeadMan | Out-Null
        $res.TaskRemoved = $true
    }
    else {
        $dm = $null
        try { $dm = @(& $Backend.DeadMan 60) } catch { $dm = @('failed: ' + $_.Exception.Message) }
        $set = $(if ($dm.Count -eq 1 -and [string]$dm[0] -ceq 'ok') { 'set to run again in 60 s' } else { 'could not be set again: ' + ((@($dm) | ForEach-Object { [string]$_ }) -join ' ') })
        $notes.Add('rules left: ' + ($left -join ' ') + '; cleanup task kept, ' + $set)
    }
    $res.Note = ($notes -join '; ')
    return $res
}

# One outage. Returns TBlock / TUnblock (QPC ticks, same clock as the probe),
# RulesAdded, RulesLeft and a Note. TBlock is 0 when the block did not
# happen (the analyzer then marks the set invalid). No rule is added unless
# the backend's DeadMan answers exactly 'ok'.
function Invoke-JlsOutage {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Backend,
        [Parameter(Mandatory = $true)][string]$App,
        [Parameter(Mandatory = $true)][string]$Program,
        [Parameter(Mandatory = $true)][double]$Seconds,
        [int]$DeadManSeconds = 60
    )
    $in = 'JLSMOOTH-' + $App + '-in'
    $out = 'JLSMOOTH-' + $App + '-out'
    $res = New-Object psobject -Property @{ TBlock = [long]0; TUnblock = [long]0; RulesAdded = 0; RulesLeft = -1; Note = '' }
    $notes = New-Object System.Collections.Generic.List[string]
    $dm = $null
    try { $dm = @(& $Backend.DeadMan $DeadManSeconds) } catch { $dm = @('failed: ' + $_.Exception.Message) }
    if ($dm.Count -ne 1 -or [string]$dm[0] -cne 'ok') {
        $notes.Add('cleanup task not verified; no rules added: ' + ((@($dm) | ForEach-Object { [string]$_ }) -join ' '))
        $left = @(& $Backend.ListRules)
        $res.RulesAdded = 0
        $res.RulesLeft = $left.Count
        if ($left.Count -gt 0) { $notes.Add('rules left: ' + ($left -join ' ')) }
        $res.Note = ($notes -join '; ').Replace(',', ';')
        return $res
    }
    $added = 0
    try {
        & $Backend.AddRule $in $Program 'Inbound' | Out-Null; $added++
        & $Backend.AddRule $out $Program 'Outbound' | Out-Null; $added++
        $res.TBlock = [System.Diagnostics.Stopwatch]::GetTimestamp()
        Start-Sleep -Milliseconds ([int][math]::Round($Seconds * 1000))
    }
    catch {
        $notes.Add('add failed: ' + $_.Exception.Message)
        $res.TBlock = [long]0
    }
    finally {
        # Outbound first, inbound last: the picture can only come back once
        # inbound is open, and TUnblock is taken right after that.
        foreach ($n in @($out, $in)) {
            try { & $Backend.RemoveRule $n | Out-Null } catch { $notes.Add('remove ' + $n + ' failed: ' + $_.Exception.Message) }
        }
        $res.TUnblock = [System.Diagnostics.Stopwatch]::GetTimestamp()
    }
    $res.RulesAdded = $added
    $left = @(& $Backend.ListRules)
    $res.RulesLeft = $left.Count
    if ($left.Count -gt 0) { $notes.Add('rules left: ' + ($left -join ' ')) }
    $res.Note = ($notes -join '; ').Replace(',', ';')
    return $res
}

# Header of <A|B>-outage.csv (same as [JlSmooth.Analyzer]::OutageHeader;
# a test checks they match).
$JlsOutageHeader = 'n,seconds,t_block_qpc,t_unblock_qpc,rules_added,rules_left,note'

# A new outage call starts from <A|B>-outage.csv with the header only. The
# file has one name per run and letter, and the probe reads it from the
# moment it is ready: a row left there by an earlier call of the same run
# would be checked against the new capture as if it had just happened (its
# unblock is long past, so the check runs at once and finds no frame of the
# new capture before it). jlsmooth-run.ps1 calls this before it starts the
# probe task. -Base and -Owner go to Write-JlsFile.
function Reset-JlsOutageCsv {
    param([Parameter(Mandatory = $true)][string]$CsvPath, [string]$Base = '', [string]$Owner = '')
    Write-JlsFile -Path $CsvPath -Text ($JlsOutageHeader + "`n") -Base $Base -Owner $Owner
}

# The program path of the app's process in the given session (the path the
# firewall rules block).
function Get-JlsAppProgram {
    param([Parameter(Mandatory = $true)][ValidateSet('jerislink', 'parsec')][string]$App,
        [Parameter(Mandatory = $true)][int]$SessionId)
    $name = $(if ($App -eq 'jerislink') { 'Jerislink' } else { 'parsecd' })
    $pp = @(Get-Process -Name $name -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $SessionId -and $_.Path })
    if ($pp.Count -eq 0) { throw ('no running ' + $name + ' in session ' + $SessionId) }
    return $pp[0].Path
}

# The outage set: one outage per duration, each followed by GapSeconds for
# the picture to come back. The CSV (header and one row per outage) is
# rewritten after each outage. Stops after an outage whose block did not
# happen (Code 1) or that left a rule (Code 2), and before or during a gap
# when Alive answers false (the probe stopped). Alive is called about every
# 500 ms. Returns Code, Done (outages done) and Note. -Base and -Owner go to
# Write-JlsFile (jlsmooth-guard.ps1): each CSV write is checked on the way,
# the first one before any firewall rule.
function Invoke-JlsOutageSchedule {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Backend,
        [Parameter(Mandatory = $true)][string]$App,
        [Parameter(Mandatory = $true)][string]$Program,
        [Parameter(Mandatory = $true)][double[]]$Durations,
        [double]$GapSeconds = 20,
        [Parameter(Mandatory = $true)][string]$CsvPath,
        [scriptblock]$Alive = { $true },
        [scriptblock]$Log = { param($m) },
        [int]$DeadManSeconds = 60,
        [string]$Base = '',
        [string]$Owner = ''
    )
    $inv = [System.Globalization.CultureInfo]::InvariantCulture
    $freq = [System.Diagnostics.Stopwatch]::Frequency
    $rows = New-Object System.Text.StringBuilder
    [void]$rows.Append($JlsOutageHeader + "`n")
    Write-JlsFile -Path $CsvPath -Text $rows.ToString() -Base $Base -Owner $Owner
    $res = New-Object psobject -Property @{ Code = 0; Done = 0; Note = '' }
    $i = 0
    foreach ($s in $Durations) {
        if (-not (& $Alive)) { $res.Note = 'the probe stopped before outage ' + ($i + 1); break }
        $i++
        $r = Invoke-JlsOutage -Backend $Backend -App $App -Program $Program -Seconds $s -DeadManSeconds $DeadManSeconds
        [void]$rows.Append(('{0},{1},{2},{3},{4},{5},{6}' -f $i, $s.ToString('F1', $inv), $r.TBlock, $r.TUnblock, $r.RulesAdded, $r.RulesLeft, $r.Note) + "`n")
        Write-JlsFile -Path $CsvPath -Text $rows.ToString() -Base $Base -Owner $Owner
        $res.Done = $i
        & $Log ('outage {0} ({1} s): blocked {2} ms, rules added {3}, left {4} {5}' -f $i, $s.ToString($inv),
            (($r.TUnblock - $r.TBlock) * 1000.0 / $freq).ToString('F0', $inv), $r.RulesAdded, $r.RulesLeft, $r.Note)
        if ($r.RulesLeft -ne 0) { $res.Code = 2; $res.Note = 'firewall rules left after outage ' + $i + ': run jlsmooth-outage.ps1 -Cleanup'; break }
        if ($r.TBlock -le 0) { $res.Code = 1; $res.Note = 'outage ' + $i + ': the block did not happen (' + $r.Note + ')'; break }
        $gap = [System.Diagnostics.Stopwatch]::StartNew()
        $stopped = $false
        while ($gap.Elapsed.TotalSeconds -lt $GapSeconds) {
            Start-Sleep -Milliseconds ([int][math]::Max(1, [math]::Min(500, ($GapSeconds - $gap.Elapsed.TotalSeconds) * 1000)))
            if (-not (& $Alive)) { $stopped = $true; break }
        }
        if ($stopped) { $res.Note = 'the probe stopped after outage ' + $i; break }
    }
    return $res
}

# The console session (the one at the screen): Id (-1 when there is none),
# User, Domain and Active. The runner binds the outage set to this session;
# the probe task must run there too. The first call compiles a small helper
# (Add-JlsCompiledType: elevated, only in -TempDir, a folder only admins can
# change).
function Get-JlsConsoleSession {
    param([string]$TempDir = '')
    if (-not ('JlsWts' -as [type])) {
        if (-not $TempDir -and (Test-JlsElevated)) { throw 'elevated, Get-JlsConsoleSession needs -TempDir (a folder only admins can change) to compile in' }
        Add-JlsCompiledType -Dir $TempDir -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class JlsWts
{
    [DllImport("kernel32.dll")] public static extern uint WTSGetActiveConsoleSessionId();
    [DllImport("wtsapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool WTSQuerySessionInformationW(IntPtr server, int session, int infoClass, out IntPtr buffer, out int bytes);
    [DllImport("wtsapi32.dll")] public static extern void WTSFreeMemory(IntPtr p);
    // WTSUserName 5, WTSDomainName 7: strings; WTSConnectState 8: an int.
    public static string Text(int session, int infoClass)
    {
        IntPtr buf; int n;
        if (!WTSQuerySessionInformationW(IntPtr.Zero, session, infoClass, out buf, out n) || buf == IntPtr.Zero) return "";
        try { return Marshal.PtrToStringUni(buf) ?? ""; } finally { WTSFreeMemory(buf); }
    }
    public static int State(int session)
    {
        IntPtr buf; int n;
        if (!WTSQuerySessionInformationW(IntPtr.Zero, session, 8, out buf, out n) || buf == IntPtr.Zero) return -1;
        try { return Marshal.ReadInt32(buf); } finally { WTSFreeMemory(buf); }
    }
}
'@
    }
    $raw = [JlsWts]::WTSGetActiveConsoleSessionId()
    if ($raw -eq [uint32]::MaxValue) { return New-Object psobject -Property @{ Id = -1; User = ''; Domain = ''; Active = $false } }
    $id = [int]$raw
    return New-Object psobject -Property @{ Id = $id; User = [JlsWts]::Text($id, 5); Domain = [JlsWts]::Text($id, 7); Active = ([JlsWts]::State($id) -eq 0) }
}

# '' when the console session is an active session (not 0) of the given
# user; otherwise why not.
function Get-JlsConsoleProblem {
    param([Parameter(Mandatory = $true)]$Session, [Parameter(Mandatory = $true)][string]$User, [string]$Domain = '')
    $id = [int]$Session.Id
    if ($id -lt 0) { return 'nobody is logged on at the screen' }
    if ($id -eq 0) { return 'the console session is session 0 (no desktop)' }
    $who = [string]$Session.Domain + '\' + [string]$Session.User
    if (-not [string]::Equals([string]$Session.User, $User, [System.StringComparison]::OrdinalIgnoreCase) -or
        ($Domain -and -not [string]::Equals([string]$Session.Domain, $Domain, [System.StringComparison]::OrdinalIgnoreCase))) {
        return ('the console session ' + $id + ' belongs to ' + $who + ', not to ' + $Domain + '\' + $User)
    }
    if (-not $Session.Active) { return ('the console session ' + $id + ' (' + $who + ') is not active') }
    return ''
}

# The probe's ready file only says that the probe is ready. '' when it
# names exactly the app and session the runner bound itself; otherwise why
# not (then the runner stops). Read with Read-JlsDataFile below -Base (the
# runner's admin-only -Root; by default the file's folder): one handle, no
# junction or link followed, at most 64 KB.
function Test-JlsReady {
    param([Parameter(Mandatory = $true)][string]$Path, [Parameter(Mandatory = $true)][string]$App, [Parameter(Mandatory = $true)][int]$SessionId, [string]$Base = '')
    $bytes = $null
    try { $bytes = Read-JlsDataFile -Path $Path -Base $Base -MaxBytes 65536 }
    catch {
        if ($_.Exception -is [System.IO.FileNotFoundException]) { return 'no ready file' }
        return ('ready file: ' + $_.Exception.Message)
    }
    $j = $null
    try { $j = (New-Object System.Text.UTF8Encoding($false)).GetString($bytes).TrimStart([char]0xFEFF) | ConvertFrom-Json } catch { return ('ready file unreadable: ' + $_.Exception.Message) }
    if (-not $j) { return 'ready file empty' }
    $a = [string]$j.app
    if ($a -cne $App) { return ('ready file names app ' + $a + ', this runner was given ' + $App) }
    $s = -1
    if (-not [int]::TryParse([string]$j.session, [System.Globalization.NumberStyles]::None, [System.Globalization.CultureInfo]::InvariantCulture, [ref]$s)) { return ('ready file session unreadable: ' + [string]$j.session) }
    if ($s -ne $SessionId) { return ('ready file names session ' + $s + ', this runner checked console session ' + $SessionId) }
    return ''
}

# The outage set as the elevated runner runs it, once the probe is ready:
# the app comes from the runner's -App and the session from the console
# session the runner checked itself; the ready file must agree with both,
# else nothing is blocked. The program is that app's process in that
# session. Always ends with the end file (code, program, note), which the
# probe waits for. Returns Code, Done, Note and Program. With -Base (the
# runner's admin-only -Root) the ready file is read below it (Test-JlsReady)
# and the end file and the outage CSV are checked on the way first, and it throws before anything is done when one is a
# junction or link or under one; every write is checked again
# (Write-JlsFile).
function Invoke-JlsRunnerOutages {
    param(
        [Parameter(Mandatory = $true)][hashtable]$Backend,
        [Parameter(Mandatory = $true)][ValidateSet('jerislink', 'parsec')][string]$App,
        [Parameter(Mandatory = $true)][int]$SessionId,
        [Parameter(Mandatory = $true)][string]$ReadyPath,
        [Parameter(Mandatory = $true)][string]$EndPath,
        [Parameter(Mandatory = $true)][string]$CsvPath,
        [Parameter(Mandatory = $true)][double[]]$Durations,
        [double]$GapSeconds = 20,
        [scriptblock]$GetProgram = { param($a, $s) Get-JlsAppProgram -App $a -SessionId $s },
        [scriptblock]$Alive = { $true },
        [scriptblock]$Log = { param($m) },
        [string]$Base = '',
        [string]$Owner = ''
    )
    if ($Base) { Assert-JlsBelow -Base $Base -Paths @($EndPath, $CsvPath) -Owner $Owner }
    $res = New-Object psobject -Property @{ Code = 2; Done = 0; Note = ''; Program = '' }
    try {
        $why = Test-JlsReady -Path $ReadyPath -App $App -SessionId $SessionId -Base $Base
        if ($why) { throw ('the probe is not where this runner expects it (ready file): ' + $why) }
        $res.Program = [string](& $GetProgram $App $SessionId)
        & $Log ($Durations.Count.ToString() + ' outages for ' + $res.Program + ' (' + $App + ', session ' + $SessionId + '), gap ' + $GapSeconds + ' s -> ' + $CsvPath)
        $s = Invoke-JlsOutageSchedule -Backend $Backend -App $App -Program $res.Program -Durations $Durations -GapSeconds $GapSeconds -CsvPath $CsvPath -Alive $Alive -Log $Log -Base $Base -Owner $Owner
        $res.Code = $s.Code; $res.Done = $s.Done; $res.Note = $s.Note
    }
    catch { $res.Code = 2; $res.Note = 'outage set failed: ' + $_.Exception.Message }
    if ($res.Note) { & $Log $res.Note }
    $text = 'code=' + $res.Code + "`nprogram=" + $res.Program + "`nnote=" + ([string]$res.Note).Replace("`r", ' ').Replace("`n", ' ') + "`n"
    Write-JlsFile -Path $EndPath -Text $text -Base $Base -Owner $Owner
    return $res
}

# The probe keeps a copy of the runner's outage CSV in the run folder (the
# analyzer reads that one). '' when it has the same bytes as the runner's;
# otherwise why not. Both are read with Read-JlsDataFile below -Base (the
# runner's admin-only -Root; by default each file's folder): one handle, no
# junction or link followed, at most 1 MB.
function Test-JlsOutageCopy {
    param([Parameter(Mandatory = $true)][string]$RunnerCsv, [Parameter(Mandatory = $true)][string]$ProbeCsv, [string]$Base = '')
    $x = $null; $y = $null
    try { $x = Read-JlsDataFile -Path $RunnerCsv -Base $Base -MaxBytes 1048576 }
    catch {
        if ($_.Exception -is [System.IO.FileNotFoundException]) { return ('no outage CSV from the runner (' + $RunnerCsv + ')') }
        return ('outage CSV: ' + $_.Exception.Message)
    }
    try { $y = Read-JlsDataFile -Path $ProbeCsv -Base $Base -MaxBytes 1048576 }
    catch {
        if ($_.Exception -is [System.IO.FileNotFoundException]) { return ('no copy of the outage CSV in the run folder (' + $ProbeCsv + ')') }
        return ('outage CSV: ' + $_.Exception.Message)
    }
    if ($x.Length -ne $y.Length) { return ($ProbeCsv + ' differs from ' + $RunnerCsv) }
    for ($i = 0; $i -lt $x.Length; $i++) { if ($x[$i] -ne $y[$i]) { return ($ProbeCsv + ' differs from ' + $RunnerCsv) } }
    return ''
}

# Run as a script (not dot-sourced).
if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    $b = New-JlsFirewallBackend
    if ($Cleanup) {
        $c = Invoke-JlsCleanup -Backend $b
        Write-Output ('JLSMOOTH rules left: ' + $c.RulesLeft + $(if ($c.TaskRemoved) { '; cleanup task removed' } else { '; ' + $c.Note }))
        exit $(if ($c.RulesLeft -eq 0) { 0 } else { 1 })
    }
    if ($List) { @(& $b.ListRules) | ForEach-Object { Write-Output $_ }; exit 0 }
    if (-not $Program) { Write-Error 'give -Program <path of the app exe>, or -Cleanup / -List'; exit 2 }
    $r = Invoke-JlsOutage -Backend $b -App $App -Program $Program -Seconds $Seconds
    $ms = ($r.TUnblock - $r.TBlock) * 1000.0 / [System.Diagnostics.Stopwatch]::Frequency
    Write-Output ('t_block_qpc={0} t_unblock_qpc={1} blocked_ms={2:F0} rules_added={3} rules_left={4} note={5}' -f $r.TBlock, $r.TUnblock, $ms, $r.RulesAdded, $r.RulesLeft, $r.Note)
    exit $(if ($r.TBlock -gt 0 -and $r.RulesLeft -eq 0) { 0 } else { 1 })
}
