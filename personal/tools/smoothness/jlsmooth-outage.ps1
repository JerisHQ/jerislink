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
  Invoke-JlsCleanup and Get-JlsRunnerProblems. A backend is a hashtable of script blocks: AddRule,
  RemoveRule, ListRules, DeadMan, UnregisterDeadMan (tests use a fake).
  Needs an elevated session (rules and the SYSTEM task).
#>
param(
    [string]$Program = '',
    [string]$App = 'app',
    [double]$Seconds = 1,
    [switch]$Cleanup,
    [switch]$List
)

$JlsOutageGroup = 'JLSMOOTH'
$JlsCleanupTaskName = 'JLSmoothCleanup'
$JlsPowerShell = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'

# SYSTEM, Administrators, TrustedInstaller: the only ones that may be able
# to change what the cleanup task runs.
$JlsTrustedSids = @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')

# Whether one access rule lets someone outside $JlsTrustedSids change what
# runs from a path. Kind: 'file' (the program), 'dir' (its folder: new
# files there could be loaded), 'parent' (a folder further up: deleting or
# renaming a child would swap the path), 'root' (the drive root, where
# Windows lets users create folders; only deleting children counts).
# Rights are FileSystemRights bits: 0x2 write / create files, 0x4 append /
# create folders, 0x40 delete child, 0x10000 delete, 0x40000 change
# permissions, 0x80000 take ownership, 0x10000000 generic all,
# 0x40000000 generic write.
function Test-JlsAce {
    param([string]$Sid, [int]$Rights, [bool]$Allow, [bool]$InheritOnly,
        [ValidateSet('file', 'dir', 'parent', 'root')][string]$Kind)
    if (-not $Allow -or $InheritOnly) { return $false }
    if ($JlsTrustedSids -contains $Sid) { return $false }
    $mask = switch ($Kind) {
        'file' { 0x2 -bor 0x4 -bor 0x10000 -bor 0x40000 -bor 0x80000 -bor 0x10000000 -bor 0x40000000 }
        'dir' { 0x2 -bor 0x4 -bor 0x40 -bor 0x10000 -bor 0x40000 -bor 0x80000 -bor 0x10000000 -bor 0x40000000 }
        'parent' { 0x40 -bor 0x10000 -bor 0x40000 -bor 0x80000 -bor 0x10000000 }
        'root' { 0x40 -bor 0x40000 -bor 0x80000 -bor 0x10000000 }
    }
    return (($Rights -band $mask) -ne 0)
}

# Owners and access rules on a file (or, with -Kind dir, a folder) and
# every folder above it that let someone outside $JlsTrustedSids change it;
# one line per problem.
function Get-JlsWriteProblems {
    param([Parameter(Mandatory = $true)][string]$Path, [ValidateSet('file', 'dir')][string]$Kind = 'file')
    $sidType = [System.Security.Principal.SecurityIdentifier]
    $p = [System.IO.Path]::GetFullPath($Path)
    $level = $Kind
    while ($p) {
        $up = [System.IO.Path]::GetDirectoryName($p)
        $k = $(if (-not $up) { 'root' } else { $level })
        $acl = Get-Acl -LiteralPath $p
        $owner = $acl.GetOwner($sidType).Value
        if ($JlsTrustedSids -notcontains $owner) { $p + ': owner ' + $owner }
        foreach ($r in $acl.GetAccessRules($true, $true, $sidType)) {
            $io = (([int]$r.PropagationFlags -band 2) -ne 0)
            if (Test-JlsAce -Sid $r.IdentityReference.Value -Rights ([int]$r.FileSystemRights) -Allow ($r.AccessControlType -eq 'Allow') -InheritOnly $io -Kind $k) {
                $p + ': ' + $r.IdentityReference.Value + ' ' + $r.FileSystemRights
            }
        }
        $level = $(if ($level -eq 'file') { 'dir' } else { 'parent' })
        $p = $up
    }
}

# What an elevated jlsmooth-run.ps1 -Mode outage relies on: the scripts it
# runs and the root folder it writes the run into, with every folder above
# them (one that others may delete or rename can be swapped). One line per
# problem, no repeats.
function Get-JlsRunnerProblems {
    param([Parameter(Mandatory = $true)][string[]]$Scripts, [Parameter(Mandatory = $true)][string]$Root)
    $all = New-Object System.Collections.Generic.List[string]
    foreach ($s in $Scripts) { foreach ($l in @(Get-JlsWriteProblems -Path $s)) { if (-not $all.Contains($l)) { $all.Add($l) } } }
    foreach ($l in @(Get-JlsWriteProblems -Path $Root -Kind dir)) { if (-not $all.Contains($l)) { $all.Add($l) } }
    return $all.ToArray()
}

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

function Test-JlsElevated {
    return ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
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

# Writes a whole file at once (a reader sees the old or the new content,
# never a part).
function Write-JlsFile {
    param([Parameter(Mandatory = $true)][string]$Path, [string]$Text = '')
    $tmp = $Path + '.tmp'
    [System.IO.File]::WriteAllText($tmp, $Text, (New-Object System.Text.UTF8Encoding($false)))
    # A reader may hold the file open for a moment: retry (up to 1 s).
    for ($i = 1; ; $i++) {
        try {
            if ([System.IO.File]::Exists($Path)) { [System.IO.File]::Replace($tmp, $Path, [System.Management.Automation.Language.NullString]::Value) }
            else { [System.IO.File]::Move($tmp, $Path) }
            return
        }
        catch { if ($i -ge 20) { throw }; Start-Sleep -Milliseconds 50 }
    }
}

# The outage set: one outage per duration, each followed by GapSeconds for
# the picture to come back. The CSV (header and one row per outage) is
# rewritten after each outage. Stops after an outage whose block did not
# happen (Code 1) or that left a rule (Code 2), and before or during a gap
# when Alive answers false (the probe stopped). Alive is called about every
# 500 ms. Returns Code, Done (outages done) and Note.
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
        [int]$DeadManSeconds = 60
    )
    $inv = [System.Globalization.CultureInfo]::InvariantCulture
    $freq = [System.Diagnostics.Stopwatch]::Frequency
    $rows = New-Object System.Text.StringBuilder
    [void]$rows.Append($JlsOutageHeader + "`n")
    Write-JlsFile $CsvPath $rows.ToString()
    $res = New-Object psobject -Property @{ Code = 0; Done = 0; Note = '' }
    $i = 0
    foreach ($s in $Durations) {
        if (-not (& $Alive)) { $res.Note = 'the probe stopped before outage ' + ($i + 1); break }
        $i++
        $r = Invoke-JlsOutage -Backend $Backend -App $App -Program $Program -Seconds $s -DeadManSeconds $DeadManSeconds
        [void]$rows.Append(('{0},{1},{2},{3},{4},{5},{6}' -f $i, $s.ToString('F1', $inv), $r.TBlock, $r.TUnblock, $r.RulesAdded, $r.RulesLeft, $r.Note) + "`n")
        Write-JlsFile $CsvPath $rows.ToString()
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
