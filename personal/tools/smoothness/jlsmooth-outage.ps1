<#
.SYNOPSIS
  Cuts one app's UDP traffic for a few seconds with Windows Firewall rules,
  then removes the rules. Used by jlsmooth.ps1 -Mode outage.

.DESCRIPTION
  Two rules, JLSMOOTH-<app>-in and JLSMOOTH-<app>-out, block UDP for the
  app's program path (group JLSMOOTH, all profiles). They are removed in a
  finally block, and before each outage a SYSTEM scheduled task
  (JLSmoothCleanup) is set to run this script with -Cleanup 60 s later, so
  the rules cannot outlive a crash.

  Run as a script:
    jlsmooth-outage.ps1 -Program <exe> -App <name> -Seconds 1   one outage
    jlsmooth-outage.ps1 -Cleanup                               remove all JLSMOOTH rules
    jlsmooth-outage.ps1 -List                                  list them
  Dot-source it (or load it with New-Module, as jlsmooth.ps1 does, so its
  parameters do not overwrite the caller's variables) to get
  New-JlsFirewallBackend and Invoke-JlsOutage. A backend is a hashtable of
  script blocks: AddRule, RemoveRule, ListRules, DeadMan (tests use a fake).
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
$JlsOutageScript = $PSCommandPath

# The firewall through the HNetCfg COM API (adds and removes a rule in a
# few ms; the NetSecurity cmdlets take hundreds of ms, which would blur the
# block and unblock times).
function New-JlsFirewallBackend {
    param([string]$ScriptPath = $JlsOutageScript, [string]$Group = $JlsOutageGroup)
    $b = @{ Group = $Group; ScriptPath = $ScriptPath }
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
    $b.DeadMan = {
        param([int]$AfterSeconds)
        $ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
        $arg = '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $ScriptPath + '" -Cleanup'
        $action = New-ScheduledTaskAction -Execute $ps -Argument $arg
        $trigger = New-ScheduledTaskTrigger -Once -At ((Get-Date).AddSeconds($AfterSeconds))
        $principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
        $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable
        Register-ScheduledTask -TaskName 'JLSmoothCleanup' -Action $action -Trigger $trigger -Principal $principal -Settings $settings -Force | Out-Null
    }.GetNewClosure()
    return $b
}

# One outage. Returns TBlock / TUnblock (QPC ticks, same clock as the probe),
# RulesAdded, RulesLeft and a Note. TBlock is 0 when the block did not
# happen (the analyzer skips such rows).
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
    & $Backend.DeadMan $DeadManSeconds | Out-Null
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

# Run as a script (not dot-sourced).
if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    $b = New-JlsFirewallBackend
    if ($Cleanup) {
        foreach ($n in @(& $b.ListRules)) { & $b.RemoveRule $n }
        $left = @(& $b.ListRules)
        Write-Output ('JLSMOOTH rules left: ' + $left.Count)
        exit $(if ($left.Count -eq 0) { 0 } else { 1 })
    }
    if ($List) { @(& $b.ListRules) | ForEach-Object { Write-Output $_ }; exit 0 }
    if (-not $Program) { Write-Error 'give -Program <path of the app exe>, or -Cleanup / -List'; exit 2 }
    $r = Invoke-JlsOutage -Backend $b -App $App -Program $Program -Seconds $Seconds
    $ms = ($r.TUnblock - $r.TBlock) * 1000.0 / [System.Diagnostics.Stopwatch]::Frequency
    Write-Output ('t_block_qpc={0} t_unblock_qpc={1} blocked_ms={2:F0} rules_added={3} rules_left={4} note={5}' -f $r.TBlock, $r.TUnblock, $ms, $r.RulesAdded, $r.RulesLeft, $r.Note)
    exit $(if ($r.TBlock -gt 0 -and $r.RulesLeft -eq 0) { 0 } else { 1 })
}
