<#
.SYNOPSIS
  H7a, dev builds only: install, remove or show the JerisLinkHost Windows service.

.DESCRIPTION
  -Install copies JerisLinkHost.exe into -Folder (default
  "$env:ProgramFiles\JerisLinkHostDev"), owned by Administrators and
  writable only by SYSTEM and Administrators (Users may read and run), and
  registers the "JerisLinkHost" service (LocalSystem, automatic start):

    "<Folder>\JerisLinkHost.exe" --service --log "<Folder>\host.log" [-HostOptions ...]

  Before it registers the service, it runs the build's JerisLinkHost.exe
  --check-service-path on the copy: the check the service makes each time
  it starts (who may change the exe, its folder and every folder above).
  A path anyone but SYSTEM and Administrators may change is refused there:
  the copy is deleted (and -Folder, when this run made it and it is
  empty), no service is registered, and the script stops with "refused to
  install the JerisLinkHost service: service path unsafe: ...". The
  service still refuses to start from such a path (service exit code 2),
  for a path changed after the install.

  -Install also registers the JerisLinkHost event source in the
  Application log, so Windows shows the text of the service's events.
  Read them with:

    Get-WinEvent -LogName Application -MaxEvents 10 -FilterXPath "*[System[Provider[@Name='JerisLinkHost']]]"

  The service writes service.log and its agent (the host itself, in the
  console session) host.log, both in -Folder. The agent listens only once
  the host has a password: JerisLinkHost.exe --connection-settings.

  -Uninstall stops and deletes the service, then deletes the files this
  script and the service made in -Folder (JerisLinkHost.exe, host.log,
  service.log) and the folder when it is empty, and removes the event
  source (Windows then no longer shows the text of earlier events: read
  them first). The host's settings and password in the registry stay.

  -Status shows the service, its exit codes, when it is not running what
  Windows logged about it in the last hour, and the last lines of both logs.

  Run it in an elevated PowerShell.

.EXAMPLE
  .\tools\host-service-dev.ps1 -Install -Exe .\build\Release\JerisLinkHost.exe

.EXAMPLE
  .\tools\host-service-dev.ps1 -Install -HostOptions '--fps', '60'

.EXAMPLE
  .\tools\host-service-dev.ps1 -Status
#>
[CmdletBinding(DefaultParameterSetName = 'Status')]
param(
    [Parameter(ParameterSetName = 'Install', Mandatory = $true)][switch]$Install,
    [Parameter(ParameterSetName = 'Install')][string]$Exe = (Join-Path $PSScriptRoot '..\build\Release\JerisLinkHost.exe'),
    [Parameter(ParameterSetName = 'Install')][string[]]$HostOptions = @(),
    [Parameter(ParameterSetName = 'Install')][switch]$NoStart,
    [Parameter(ParameterSetName = 'Uninstall', Mandatory = $true)][switch]$Uninstall,
    [Parameter(ParameterSetName = 'Status')][switch]$Status,
    [string]$Folder = (Join-Path $env:ProgramFiles 'JerisLinkHostDev')
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$Name = 'JerisLinkHost'
$Files = @('JerisLinkHost.exe', 'host.log', 'service.log')
$EventSourceKey = "HKLM:\SYSTEM\CurrentControlSet\Services\EventLog\Application\$Name"
# The service's events, in the Application log (the same query as in .DESCRIPTION).
$EventXPath = "*[System[Provider[@Name='$Name']]]"

function Assert-Admin {
    $p = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
    if (-not $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Run this in an elevated PowerShell (Run as administrator).'
    }
}

function Invoke-Native([string]$File, [string[]]$Arguments) {
    $out = & $File @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$File $($Arguments -join ' ') failed, exit $LASTEXITCODE`: $out" }
}

# One argument for the service's command line, as the C runtime reads it.
function ConvertTo-ArgText([string]$a) {
    if ($a -ne '' -and $a -notmatch '[\s"]') { return $a }
    $q = $a -replace '(\\*)"', '$1$1\"'
    $q = $q -replace '(\\+)$', '$1$1'
    return '"' + $q + '"'
}

function Remove-HostService {
    $svc = Get-Service -Name $Name -ErrorAction SilentlyContinue
    if (-not $svc) { return $false }
    if ($svc.Status -ne 'Stopped') {
        $procId = (Get-CimInstance -ClassName Win32_Service -Filter "Name='$Name'").ProcessId
        Stop-Service -Name $Name -Force
        $svc.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(30))
        # "Stopped" comes before the process is gone, and its exe cannot be
        # deleted while it runs.
        if ($procId) { Wait-Process -Id $procId -Timeout 30 -ErrorAction SilentlyContinue }
        if ($procId -and (Get-Process -Id $procId -ErrorAction SilentlyContinue)) {
            throw "service $Name stopped but its process $procId is still running"
        }
    }
    Invoke-Native 'sc.exe' @('delete', $Name)
    for ($i = 0; $i -lt 50 -and (Get-Service -Name $Name -ErrorAction SilentlyContinue); $i++) {
        Start-Sleep -Milliseconds 200
    }
    if (Get-Service -Name $Name -ErrorAction SilentlyContinue) {
        throw "service $Name is marked for deletion but still there; close services.msc or reboot"
    }
    return $true
}

# A file in -Folder: owned by Administrators, its ACL only what it inherits
# from -Folder. (icacls /T would copy the folder's (OI)(CI) grants, which
# do not apply to files, and leave files nobody may open.)
function Set-InheritedAcl([string]$Path) {
    Invoke-Native 'icacls.exe' @($Path, '/setowner', '*S-1-5-32-544', '/C', '/Q')
    Invoke-Native 'icacls.exe' @($Path, '/reset', '/C', '/Q')
}

# The source the service's events (ReportEvent, one string each) are shown
# with: the .NET message file, whose every event ID is "%1".
function Register-EventSource {
    if (-not (Test-Path -LiteralPath $EventSourceKey)) { New-Item -Path $EventSourceKey -Force | Out-Null }
    New-ItemProperty -LiteralPath $EventSourceKey -Name EventMessageFile -PropertyType ExpandString -Force -Value '%SystemRoot%\Microsoft.NET\Framework64\v4.0.30319\EventLogMessages.dll' | Out-Null
    New-ItemProperty -LiteralPath $EventSourceKey -Name TypesSupported -PropertyType DWord -Value 7 -Force | Out-Null
}

function Unregister-EventSource {
    if (-not (Test-Path -LiteralPath $EventSourceKey)) { return $false }
    Remove-Item -LiteralPath $EventSourceKey -Recurse -Force
    return $true
}

# The newest events matching an XPath query; none is an empty list, any
# other error stops the script.
function Get-EventsByXPath([string]$Log, [string]$XPath, [int]$Max) {
    try {
        Get-WinEvent -LogName $Log -FilterXPath $XPath -MaxEvents $Max -ErrorAction Stop
    } catch {
        if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound*') { throw }
    }
}

# Why the service is not running: what the Service Control Manager (System
# log) said about it and what the service (Application log) said, since -Since.
function Show-ServiceEvents([datetime]$Since) {
    $scm = @(Get-EventsByXPath 'System' "*[System[Provider[@Name='Service Control Manager']]]" 50 |
        Where-Object { $_.TimeCreated -ge $Since -and $_.Message -match 'JerisLink' } | Select-Object -First 5)
    $own = @(Get-EventsByXPath 'Application' $EventXPath 20 |
        Where-Object { $_.TimeCreated -ge $Since } | Select-Object -First 5)
    foreach ($e in $scm + $own) { Write-Host "event $($e.LogName) $($e.Id) $($e.TimeCreated.ToString('s')): $($e.Message)" }
    if (-not ($scm.Count + $own.Count)) { Write-Host "no event about $Name since $($Since.ToString('s'))" }
}

switch ($PSCmdlet.ParameterSetName) {
    'Install' {
        Assert-Admin
        $src = (Resolve-Path -LiteralPath $Exe).Path
        if (Remove-HostService) { Write-Host "removed the old $Name service" }
        $madeFolder = -not (Test-Path -LiteralPath $Folder)
        New-Item -ItemType Directory -Force -Path $Folder | Out-Null
        # Owned by Administrators; only SYSTEM and Administrators may write,
        # Users read and run. Nothing inherited from above.
        Invoke-Native 'icacls.exe' @($Folder, '/setowner', '*S-1-5-32-544', '/C', '/Q')
        Invoke-Native 'icacls.exe' @($Folder, '/inheritance:r', '/grant:r', '*S-1-5-18:(OI)(CI)F',
            '*S-1-5-32-544:(OI)(CI)F', '*S-1-5-32-545:(OI)(CI)RX', '/C', '/Q')
        $dest = Join-Path $Folder 'JerisLinkHost.exe'
        # Files an earlier install left get the folder's ACL first, so they can be replaced.
        foreach ($f in $Files) {
            $p = Join-Path $Folder $f
            if (Test-Path -LiteralPath $p) { Set-InheritedAcl $p }
        }
        Copy-Item -LiteralPath $src -Destination $dest -Force
        Set-InheritedAcl $dest
        # The check the service makes when it starts, made now, before there
        # is a service: by the build's exe (the copy is never run), on the
        # copy where the service would run it.
        $check = (& $src --check-service-path $dest) -join ' '
        $checkExit = $LASTEXITCODE
        if ($checkExit -ne 0 -or $check -notmatch '^service path ok: ') {
            Remove-Item -LiteralPath $dest -Force
            if ($madeFolder -and -not (Get-ChildItem -LiteralPath $Folder -Force)) { Remove-Item -LiteralPath $Folder -Force }
            throw "refused to install the $Name service: $check (exit $checkExit)"
        }
        Write-Host $check
        Register-EventSource
        $parts = @((ConvertTo-ArgText $dest), '--service', '--log', (ConvertTo-ArgText (Join-Path $Folder 'host.log')))
        $parts += @($HostOptions | ForEach-Object { ConvertTo-ArgText $_ })
        $binPath = $parts -join ' '
        New-Service -Name $Name -BinaryPathName $binPath -DisplayName 'JerisLink Host (dev)' `
            -Description 'JerisLink host (unsigned dev build): starts the host in the console session.' `
            -StartupType Automatic | Out-Null
        # The service itself restarts its agent; this is for the service.
        Invoke-Native 'sc.exe' @('failure', $Name, 'reset=', '86400', 'actions=', 'restart/5000/restart/30000/restart/60000')
        Write-Host "installed $Name`: $binPath"
        if (-not $NoStart) {
            $since = (Get-Date).AddSeconds(-2)
            try {
                Start-Service -Name $Name
            } catch {
                Write-Host "Start-Service: $($_.Exception.Message)"
                $s = Get-CimInstance -ClassName Win32_Service -Filter "Name='$Name'"
                Write-Host "$Name`: $($s.State), exit $($s.ExitCode), service-specific $($s.ServiceSpecificExitCode)"
                Show-ServiceEvents $since
                throw
            }
            Write-Host "started $Name; logs: $(Join-Path $Folder 'service.log'), $(Join-Path $Folder 'host.log')"
        }
    }
    'Uninstall' {
        Assert-Admin
        if (Remove-HostService) { Write-Host "removed the $Name service" } else { Write-Host "no $Name service" }
        if (Unregister-EventSource) { Write-Host "removed the $Name event source" }
        foreach ($f in $Files) {
            $p = Join-Path $Folder $f
            if (Test-Path -LiteralPath $p) {
                Set-InheritedAcl $p
                Remove-Item -LiteralPath $p -Force
                Write-Host "deleted $p"
            }
        }
        if ((Test-Path -LiteralPath $Folder) -and -not (Get-ChildItem -LiteralPath $Folder -Force)) {
            Remove-Item -LiteralPath $Folder -Force
            Write-Host "deleted $Folder"
        } elseif (Test-Path -LiteralPath $Folder) {
            Write-Host "kept $Folder (it has other files)"
        }
    }
    'Status' {
        $svc = Get-CimInstance -ClassName Win32_Service -Filter "Name='$Name'"
        if (-not $svc) { Write-Host "no $Name service"; return }
        $svc | Select-Object Name, State, StartMode, StartName, ProcessId, ExitCode, ServiceSpecificExitCode, PathName |
            Format-List | Out-String | Write-Host
        if ($svc.State -ne 'Running') { Show-ServiceEvents (Get-Date).AddHours(-1) }
        foreach ($f in 'service.log', 'host.log') {
            $p = Join-Path $Folder $f
            if (Test-Path -LiteralPath $p) {
                Write-Host "--- $p (last 20 lines)"
                Get-Content -LiteralPath $p -Tail 20 | ForEach-Object { Write-Host $_ }
            }
        }
    }
}
