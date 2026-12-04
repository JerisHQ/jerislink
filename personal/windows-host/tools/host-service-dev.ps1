<#
.SYNOPSIS
  H7a, dev builds only: install, remove or show the JerisLinkHost Windows service.

.DESCRIPTION
  -Install copies JerisLinkHost.exe into -Folder (default
  "$env:ProgramFiles\JerisLinkHostDev"), owned by Administrators and
  writable only by SYSTEM and Administrators (Users may read and run), and
  registers the "JerisLinkHost" service (LocalSystem, automatic start):

    "<Folder>\JerisLinkHost.exe" --service --log "<Folder>\host.log" [-HostOptions ...]

  The service refuses to start from a folder anyone else may write to
  (service exit code 2), so do not point it at a build folder.
  The service writes service.log and its agent (the host itself, in the
  console session) host.log, both in -Folder. The agent listens only once
  the host has a password: JerisLinkHost.exe --connection-settings.

  -Uninstall stops and deletes the service, then deletes the files this
  script and the service made in -Folder (JerisLinkHost.exe, host.log,
  service.log) and the folder when it is empty. The host's settings and
  password in the registry stay.

  -Status shows the service, its exit codes and the last lines of both logs.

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
        Stop-Service -Name $Name -Force
        $svc.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(30))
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

switch ($PSCmdlet.ParameterSetName) {
    'Install' {
        Assert-Admin
        $src = (Resolve-Path -LiteralPath $Exe).Path
        if (Remove-HostService) { Write-Host "removed the old $Name service" }
        New-Item -ItemType Directory -Force -Path $Folder | Out-Null
        $dest = Join-Path $Folder 'JerisLinkHost.exe'
        Copy-Item -LiteralPath $src -Destination $dest -Force
        # Owned by Administrators; only SYSTEM and Administrators may write,
        # Users read and run. Nothing inherited from above.
        Invoke-Native 'icacls.exe' @($Folder, '/setowner', '*S-1-5-32-544', '/T', '/C', '/Q')
        Invoke-Native 'icacls.exe' @($Folder, '/inheritance:r', '/grant:r', '*S-1-5-18:(OI)(CI)F',
            '*S-1-5-32-544:(OI)(CI)F', '*S-1-5-32-545:(OI)(CI)RX', '/T', '/C', '/Q')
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
            Start-Service -Name $Name
            Write-Host "started $Name; logs: $(Join-Path $Folder 'service.log'), $(Join-Path $Folder 'host.log')"
        }
    }
    'Uninstall' {
        Assert-Admin
        if (Remove-HostService) { Write-Host "removed the $Name service" } else { Write-Host "no $Name service" }
        foreach ($f in $Files) {
            $p = Join-Path $Folder $f
            if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force; Write-Host "deleted $p" }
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
        foreach ($f in 'service.log', 'host.log') {
            $p = Join-Path $Folder $f
            if (Test-Path -LiteralPath $p) {
                Write-Host "--- $p (last 20 lines)"
                Get-Content -LiteralPath $p -Tail 20 | ForEach-Object { Write-Host $_ }
            }
        }
    }
}
