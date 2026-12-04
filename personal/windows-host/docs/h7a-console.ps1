<#
.SYNOPSIS
  H7a hand-test helper: console-session actions for a tester that has only an
  elevated remote shell (for example OpenSSH) on <test-host> and <viewer-machine>.

.DESCRIPTION
  Used by docs/h7a-service-runbook.md, Steps 3.2-3.5 and Section 4. Disposable
  test machines only. Run it from an elevated PowerShell (Windows PowerShell 5.1
  or PowerShell 7) from a folder only SYSTEM and Administrators may change
  (the runbook stages it in "%ProgramFiles%\JerisLinkHostStage" on <test-host>
  and "%ProgramFiles%\JerisLinkViewerStage" on <viewer-machine>): it refuses to
  run from anywhere else.

  A remote shell has no desktop. Actions that need one (screenshots, windows,
  keyboard and mouse, clipboard) run this script again inside the console
  session, as the user signed in there, through a temporary scheduled task
  (named H7aConsole-*); the result comes back to the remote shell. Files go to
  "%ProgramData%\JerisLinkH7aTest" (SYSTEM and Administrators; the console user
  may write "out" and "viewer" and read "secret"). -Out copies a result there.

  Every action prints "h7a.<action> key=value ..." lines. A line with
  "error=" means the action did not do what it says; the runbook says what to
  record then.

  Actions (both machines):
    status                      console session, its user, sign-in screen / lock (LogonUI),
                                UAC prompt (consent.exe), JerisLink processes
    prepare                     make %ProgramData%\JerisLinkH7aTest for the console user
    password-store -Password p  keep the throwaway test password (DPAPI, this machine only;
                                never printed)
    password-forget             delete it
    shot -Out f.png             screenshot of the console session's desktop
    screen-grid -Out f.txt      8x6 mean colours of the primary screen
    grid-diff -Before a -After b [-Tolerance n]
                                compare two grids (files, or the "rect=... cells=..." text the
                                grid actions print): largest cell difference, same=1 when it is
                                <= n (default 12); after_dark=1 when every cell of -After is dark
    clip-set -Text t | clip-get the console user's clipboard (text)
    run -Exe e [-Arguments a] [-Elevated] [-Env 'N=V'] [-ViewerEnv] [-TimeoutSec n]
                                run a program in the console session, return its exit code
    make-file -Name n           a small test file in the out folder (prints its path and SHA-256)
    received -Name n [-Delete]  a file JerisLink received for the console user (Downloads\JerisLink):
                                size, owner, SHA-256; -Delete removes it afterwards
    disconnect                  disconnect the console session: the console shows the sign-in
                                screen and the session stays signed in (tsdiscon, as SYSTEM)
    attach [-SessionId n]       put that session back on the console (tscon, as SYSTEM);
                                default: the one "disconnect" left
    cleanup                     stop and remove the H7aConsole-* tasks, the viewer this helper
                                started, and the password file

  <test-host> only:
    password-set [-Exe e]       open JerisLinkHost.exe --connection-settings (elevated, in the
                                console session), type the stored password into both boxes,
                                press the set button, screenshot, close the window
    input-target -Seconds n     full-screen test picture with a text box that logs clicks and
                                typing (out\input-target.log); input-log prints the log so far,
                                input-target-stop ends it and prints the log
    uac                         ask for elevation from the console user's own desktop: a UAC
                                prompt on the secure desktop. Approval would write
                                out\uac-marker.txt (it must never appear)
    uac-dismiss                 end the UAC prompt (stops consent.exe) and report the result
    lock                        lock the console session (LockWorkStation)
    unlock                      disconnect and attach the session again (no password typed)
    tone -Seconds n             a quiet test tone on the default output
    gate                        the host's last desktop.gate line, its agent and the input and
                                frame counters of the last stats line

  <viewer-machine> only:
    viewer-start -HostIp ip [-Exe e]  start the viewer in the console session (default: the
                                Jerislink.exe next to this script) with its own LOCALAPPDATA and
                                TEMP; the user's saved viewer address is kept and put back by
                                viewer-stop. It runs at most 4 hours
    viewer-connect -HostIp ip   fill the launch screen (stored password, Remember off), Connect
    viewer-state                the viewer's windows
    viewer-shot -Out f.png      screenshot of the viewer window only
    viewer-grid -Out f.txt [-SourceWidth w -SourceHeight h]
                                8x6 mean colours of the picture in the viewer window
    viewer-input [-Click] [-Text abc] [-Keys Enter,Esc,Space,Tab,AltY,AltN,CtrlV,CtrlC]
                                bring the viewer to the front, click the middle of its picture,
                                type (a-z 0-9 and -) and press keys: they go to the host. With
                                nothing else it only brings the viewer to the front
    viewer-stop                 close the viewer this helper started and put the saved address back

  Example:
    & "$env:ProgramFiles\JerisLinkHostStage\h7a-console.ps1" status
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [ValidateSet('status', 'prepare', 'password-store', 'password-forget', 'password-set', 'shot',
        'screen-grid', 'grid-diff', 'clip-set', 'clip-get', 'run', 'make-file', 'disconnect', 'attach',
        'input-target', 'input-target-stop', 'uac', 'uac-dismiss', 'lock', 'unlock', 'tone', 'gate',
        'viewer-start', 'viewer-connect', 'viewer-state', 'viewer-shot', 'viewer-grid', 'viewer-input',
        'viewer-stop', 'input-log', 'received', 'cleanup', 'in-session')]
    [string]$Action,
    [string]$Out,
    [string]$Exe,
    [string]$Arguments = '',
    [string]$HostIp,
    [string]$Text,
    [string[]]$Keys,
    [switch]$Click,
    [int]$SessionId = -1,
    [int]$Seconds = 600,
    [int]$TimeoutSec = 60,
    [switch]$Elevated,
    [string[]]$Env,
    [switch]$ViewerEnv,
    [string]$Before,
    [string]$After,
    [int]$Tolerance = 12,
    [string]$Password,
    [string]$Name,
    [int]$SourceWidth = 0,
    [int]$SourceHeight = 0,
    [switch]$Delete,
    # internal: the in-session half
    [string]$Blob
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2

$Root = Join-Path $env:ProgramData 'JerisLinkH7aTest'
$OutDir = Join-Path $Root 'out'
$SecretDir = Join-Path $Root 'secret'
$ViewerDir = Join-Path $Root 'viewer'
$SecretFile = Join-Path $SecretDir 'test-password.bin'
$LastDisc = Join-Path $Root 'disconnected-session.txt'
$HostDir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$HostExe = Join-Path $HostDir 'JerisLinkHost.exe'
$HostLog = Join-Path $HostDir 'host.log'
$Ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$Self = $PSCommandPath

if (-not ('H7aWts' -as [type])) { Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class H7aWts {
    [DllImport("kernel32.dll")] public static extern uint WTSGetActiveConsoleSessionId();
    [DllImport("wtsapi32.dll", SetLastError = true)] static extern bool WTSEnumerateSessionsW(IntPtr server, int reserved, int version, out IntPtr info, out int count);
    [DllImport("wtsapi32.dll", SetLastError = true)] static extern bool WTSQuerySessionInformationW(IntPtr server, int sessionId, int infoClass, out IntPtr buf, out int bytes);
    [DllImport("wtsapi32.dll")] static extern void WTSFreeMemory(IntPtr p);
    [StructLayout(LayoutKind.Sequential)] struct SessionInfo { public int SessionId; public IntPtr WinStationName; public int State; }
    static readonly string[] States = { "Active", "Connected", "ConnectQuery", "Shadow", "Disconnected", "Idle", "Listen", "Reset", "Down", "Init" };
    static string Query(int id, int cls) {
        IntPtr b; int n;
        if (!WTSQuerySessionInformationW(IntPtr.Zero, id, cls, out b, out n)) return "";
        try { return Marshal.PtrToStringUni(b) ?? ""; } finally { WTSFreeMemory(b); }
    }
    // "id|station|state|DOMAIN\user" (user empty when nobody is signed in to it).
    public static string[] Sessions() {
        var list = new List<string>();
        IntPtr p; int count;
        if (!WTSEnumerateSessionsW(IntPtr.Zero, 0, 1, out p, out count)) return list.ToArray();
        try {
            int size = Marshal.SizeOf(typeof(SessionInfo));
            for (int i = 0; i < count; i++) {
                var s = (SessionInfo)Marshal.PtrToStructure(new IntPtr(p.ToInt64() + (long)i * size), typeof(SessionInfo));
                string user = Query(s.SessionId, 5), dom = Query(s.SessionId, 7);
                string state = s.State >= 0 && s.State < States.Length ? States[s.State] : s.State.ToString();
                list.Add(s.SessionId + "|" + (Marshal.PtrToStringUni(s.WinStationName) ?? "") + "|" + state + "|" +
                         (user.Length > 0 ? dom + "\\" + user : ""));
            }
        } finally { WTSFreeMemory(p); }
        return list.ToArray();
    }
}
'@ }

function Say([string]$line) { Write-Output $line }

function Get-Sessions {
    foreach ($s in [H7aWts]::Sessions()) {
        $f = $s.Split('|')
        [pscustomobject]@{ Id = [int]$f[0]; Station = $f[1]; State = $f[2]; User = $f[3] }
    }
}

function Get-Console {
    $id = [int][H7aWts]::WTSGetActiveConsoleSessionId()
    $s = Get-Sessions | Where-Object { $_.Id -eq $id } | Select-Object -First 1
    $logonUi = @(Get-Process -Name LogonUI -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $id }).Count -gt 0
    $consent = @(Get-Process -Name consent -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $id }).Count -gt 0
    [pscustomobject]@{
        Id = $id
        User = $(if ($s) { $s.User } else { '' })
        State = $(if ($s) { $s.State } else { 'none' })
        LogonUi = $logonUi
        Consent = $consent
    }
}

# --- the helper's own folder: only SYSTEM, Administrators and TrustedInstaller may change it ---
$AdminSids = @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')
# WriteData/AddFile, AppendData/AddSubdirectory, WriteEA, DeleteChild, WriteAttributes, Delete,
# WRITE_DAC, WRITE_OWNER, GENERIC_ALL, GENERIC_WRITE
$WriteMask = 0x500D0156
function Get-PathProblem([string]$Path) {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { return "$Path is a link (reparse point)" }
    $acl = Get-Acl -LiteralPath $Path
    $owner = $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value
    if ($AdminSids -notcontains $owner) { return "$Path is owned by $owner" }
    foreach ($ace in $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
        if ($ace.AccessControlType -ne 'Allow') { continue }
        if ($ace.PropagationFlags -band [Security.AccessControl.PropagationFlags]::InheritOnly) { continue }
        $sid = $ace.IdentityReference.Value
        if ($AdminSids -contains $sid) { continue }
        if (([int64]$ace.FileSystemRights -band $WriteMask) -ne 0) { return "$Path`: $sid may change it ($($ace.FileSystemRights))" }
    }
    return $null
}
function Assert-SafeSelf {
    foreach ($p in @($Self, (Split-Path -Parent $Self))) {
        $bad = Get-PathProblem $p
        if ($bad) { throw "refusing to run: $bad. Stage this script in a folder only SYSTEM and Administrators may change (see the runbook)." }
    }
}

function Assert-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    if (-not ([Security.Principal.WindowsPrincipal]$id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'run this from an elevated PowerShell (Run as administrator)'
    }
}

function Get-ConsoleUser {
    $c = Get-Console
    if (-not $c.User) { throw "nobody is signed in on the console (session $($c.Id), $($c.State)); in-session actions need a signed-in console user" }
    return $c
}

function Invoke-Icacls([string[]]$a) {
    $o = & icacls.exe @a 2>&1
    if ($LASTEXITCODE -ne 0) { throw "icacls $($a -join ' ') exit $LASTEXITCODE`: $o" }
}

function Initialize-Root {
    $c = Get-ConsoleUser
    $sid = ([Security.Principal.NTAccount]$c.User).Translate([Security.Principal.SecurityIdentifier]).Value
    if (Test-Path -LiteralPath $Root) {
        $owner = (Get-Acl -LiteralPath $Root).GetOwner([Security.Principal.SecurityIdentifier]).Value
        if ($AdminSids -notcontains $owner) { throw "$Root exists and is owned by $owner; delete it, then run prepare again" }
        if ((Get-Item -LiteralPath $Root -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "$Root is a link; delete it, then run prepare again" }
    } else {
        New-Item -ItemType Directory -Path $Root | Out-Null
    }
    Invoke-Icacls @($Root, '/setowner', '*S-1-5-32-544', '/Q')
    Invoke-Icacls @($Root, '/inheritance:r', '/grant:r', '*S-1-5-18:(OI)(CI)F', '*S-1-5-32-544:(OI)(CI)F', '/Q')
    foreach ($d in $OutDir, $SecretDir, $ViewerDir, (Join-Path $ViewerDir 'local'), (Join-Path $ViewerDir 'temp')) {
        if (-not (Test-Path -LiteralPath $d)) { New-Item -ItemType Directory -Path $d | Out-Null }
    }
    Invoke-Icacls @($OutDir, '/grant:r', "*$($sid):(OI)(CI)M", '/Q')
    Invoke-Icacls @($ViewerDir, '/grant:r', "*$($sid):(OI)(CI)M", '/Q')
    Invoke-Icacls @($SecretDir, '/grant:r', "*$($sid):(OI)(CI)RX", '/Q')
    return [pscustomobject]@{ User = $c.User; Sid = $sid; Session = $c.Id }
}

function Remove-Task([string]$TaskName) {
    if (Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue) {
        Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
        Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false
    }
}

function Wait-TaskStopped([string]$TaskName, [int]$Timeout) {
    $deadline = (Get-Date).AddSeconds($Timeout)
    Start-Sleep -Milliseconds 300
    while ((Get-Date) -lt $deadline) {
        $t = Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
        if (-not $t -or $t.State -ne 'Running') { return $true }
        Start-Sleep -Milliseconds 300
    }
    return $false
}

function Read-Text([string]$Path) { [IO.File]::ReadAllText($Path, [Text.Encoding]::UTF8) }

# Run this script's in-session half in the console session as the console user.
# -Wait:$false leaves it running (input-target, uac) under -TaskName; -Keep reads the
# result and leaves the task running (the viewer: it ends with the task).
function Invoke-InSession {
    param([string]$Inner, [hashtable]$Data = @{}, [switch]$Highest, [int]$Timeout = 60,
          [bool]$Wait = $true, [string]$TaskName, [int]$Minutes = 0, [switch]$Keep)
    $u = Initialize-Root
    $tag = [guid]::NewGuid().ToString('N').Substring(0, 8)
    if (-not $TaskName) { $TaskName = "H7aConsole-$tag" }
    $resultFile = Join-Path $OutDir "result-$tag.txt"
    $Data['inner'] = $Inner
    $Data['result'] = $resultFile
    $json = ConvertTo-Json -InputObject $Data -Compress
    $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($json))
    $arg = "-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$Self`" in-session -Blob $b64"
    if ($Minutes -le 0) { $Minutes = [math]::Ceiling($Timeout / 60) + 1 }
    $a = New-ScheduledTaskAction -Execute $Ps -Argument $arg -WorkingDirectory $OutDir
    $level = if ($Highest) { 'Highest' } else { 'Limited' }
    $p = New-ScheduledTaskPrincipal -UserId $u.User -LogonType Interactive -RunLevel $level
    $s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
        -ExecutionTimeLimit (New-TimeSpan -Minutes $Minutes) -MultipleInstances IgnoreNew
    Register-ScheduledTask -TaskName $TaskName -Action $a -Principal $p -Settings $s -Force | Out-Null
    Start-ScheduledTask -TaskName $TaskName
    if (-not $Wait) { return [pscustomobject]@{ Task = $TaskName; Result = $resultFile; User = $u.User } }
    $started = Get-Date
    $deadline = $started.AddSeconds($Timeout)
    while ((Get-Date) -lt $deadline -and -not (Test-Path -LiteralPath $resultFile)) {
        Start-Sleep -Milliseconds 300
        $t = Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
        # Ended without a result (give the scheduler a few seconds to start it first).
        if ((-not $t -or $t.State -ne 'Running') -and ((Get-Date) - $started).TotalSeconds -gt 5) {
            Start-Sleep -Milliseconds 500; break
        }
    }
    $text = if (Test-Path -LiteralPath $resultFile) { Read-Text $resultFile } else {
        $info = Get-ScheduledTaskInfo -TaskName $TaskName -ErrorAction SilentlyContinue
        "h7a.$Inner error=no_result task_result=$(if ($info) { '0x{0:x}' -f $info.LastTaskResult } else { 'none' }) user=$($u.User) level=$level"
    }
    Remove-Item -LiteralPath $resultFile -Force -ErrorAction SilentlyContinue
    if (-not $Keep) {
        # Let it exit on its own: stopping a task also ends what it started.
        [void](Wait-TaskStopped $TaskName 10)
        Remove-Task $TaskName
    }
    return $text.TrimEnd()
}

# SYSTEM, for tscon / tsdiscon (no password needed).
function Invoke-AsSystem([string]$File, [string]$ArgText) {
    $TaskName = 'H7aConsole-system'
    $a = New-ScheduledTaskAction -Execute $File -Argument $ArgText
    $p = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
    $s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes 2)
    Register-ScheduledTask -TaskName $TaskName -Action $a -Principal $p -Settings $s -Force | Out-Null
    Start-ScheduledTask -TaskName $TaskName
    [void](Wait-TaskStopped $TaskName 30)
    $r = (Get-ScheduledTaskInfo -TaskName $TaskName).LastTaskResult
    Remove-Task $TaskName
    return $r
}

function Copy-Result([string]$From, [string]$To) {
    if (-not $To) { return $From }
    $dir = Split-Path -Parent $To
    if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    Copy-Item -LiteralPath $From -Destination $To -Force
    return $To
}

function Show-Console([string]$Prefix) {
    $c = Get-Console
    Say "$Prefix console_session=$($c.Id) state=$($c.State) console_user=$(if ($c.User) { $c.User } else { 'none' }) logonui=$([int]$c.LogonUi) consent=$([int]$c.Consent)"
}

function Get-ViewerProcs([string]$Path) {
    @(Get-CimInstance Win32_Process -Filter "Name='Jerislink.exe'" | Where-Object {
        $_.ExecutablePath -and [string]::Equals($_.ExecutablePath, $Path, [StringComparison]::OrdinalIgnoreCase) })
}

function Get-StagedViewer {
    if ($Exe) { return (Resolve-Path -LiteralPath $Exe).Path }
    $p = Join-Path (Split-Path -Parent $Self) 'Jerislink.exe'
    if (-not (Test-Path -LiteralPath $p)) { throw "no -Exe and no Jerislink.exe next to this script" }
    return $p
}

function Get-StoredPassword {
    Add-Type -AssemblyName System.Security
    if (-not (Test-Path -LiteralPath $SecretFile)) { throw 'no stored test password: run password-store first' }
    $plain = [Security.Cryptography.ProtectedData]::Unprotect([IO.File]::ReadAllBytes($SecretFile), $null, 'LocalMachine')
    try { return [Text.Encoding]::UTF8.GetString($plain) } finally { [Array]::Clear($plain, 0, $plain.Length) }
}

# ======================= the in-session half =======================
function Initialize-Ui {
    Add-Type -AssemblyName System.Drawing, System.Windows.Forms
    if (-not ('H7aUi' -as [type])) { Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System;
using System.Text;
using System.Drawing;
using System.Drawing.Imaging;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class H7aUi {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
    [StructLayout(LayoutKind.Sequential)] public struct MOUSEINPUT { public int dx, dy; public uint mouseData, dwFlags, time; public IntPtr extra; }
    [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk, wScan; public uint dwFlags, time; public IntPtr extra; }
    [StructLayout(LayoutKind.Explicit)] public struct INPUTUNION { [FieldOffset(0)] public MOUSEINPUT mi; [FieldOffset(0)] public KEYBDINPUT ki; }
    [StructLayout(LayoutKind.Sequential)] public struct INPUT { public uint type; public INPUTUNION u; }
    public delegate bool EnumProc(IntPtr h, IntPtr l);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] public static extern bool IsWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool IsWindowEnabled(IntPtr h);
    [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern IntPtr GetDlgItem(IntPtr h, int id);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, string l);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, StringBuilder l);
    [DllImport("user32.dll")] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
    [DllImport("user32.dll", EntryPoint = "GetWindowLongPtrW")] public static extern IntPtr GetWindowLongPtr(IntPtr h, int i);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
    [DllImport("user32.dll")] public static extern int GetSystemMetrics(int i);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern uint SendInput(uint n, INPUT[] inputs, int size);
    [DllImport("user32.dll")] public static extern uint MapVirtualKeyW(uint code, uint type);
    [DllImport("user32.dll")] public static extern bool LockWorkStation();
    public static string Cls(IntPtr h) { var s = new StringBuilder(256); GetClassNameW(h, s, 256); return s.ToString(); }
    // WM_GETTEXT works across processes, for controls too.
    public static string Txt(IntPtr h) { var s = new StringBuilder(2048); SendMessageW(h, 0x000D, (IntPtr)2048, s); return s.ToString(); }
    public static IntPtr[] TopWindows(uint[] pids) {
        var list = new List<IntPtr>();
        EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p);
            if (Array.IndexOf(pids, p) >= 0 && IsWindowVisible(h)) list.Add(h); return true; }, IntPtr.Zero);
        return list.ToArray();
    }
    public static uint Send(INPUT i) { return SendInput(1, new INPUT[] { i }, Marshal.SizeOf(typeof(INPUT))); }
    public static uint Key(ushort vk, bool up) {
        var i = new INPUT(); i.type = 1; i.u.ki.wVk = vk; i.u.ki.wScan = (ushort)MapVirtualKeyW(vk, 0);
        i.u.ki.dwFlags = up ? 2u : 0u; return Send(i);
    }
    public static uint MoveTo(int x, int y) {
        int vx = GetSystemMetrics(76), vy = GetSystemMetrics(77), vw = GetSystemMetrics(78), vh = GetSystemMetrics(79);
        var i = new INPUT(); i.type = 0;
        i.u.mi.dx = (int)Math.Round((x - vx) * 65535.0 / Math.Max(1, vw - 1));
        i.u.mi.dy = (int)Math.Round((y - vy) * 65535.0 / Math.Max(1, vh - 1));
        i.u.mi.dwFlags = 0x0001 | 0x8000 | 0x4000;  // MOVE | ABSOLUTE | VIRTUALDESK
        return Send(i);
    }
    public static uint Button(bool up) { var i = new INPUT(); i.type = 0; i.u.mi.dwFlags = up ? 0x0004u : 0x0002u; return Send(i); }
    // A lone Alt press lets this process move another window to the front.
    public static bool Front(IntPtr h) {
        if (GetForegroundWindow() == h) return true;
        if (IsIconic(h)) ShowWindow(h, 9);
        Key(0x12, false); Key(0x12, true);
        SetForegroundWindow(h);
        System.Threading.Thread.Sleep(300);
        return GetForegroundWindow() == h;
    }
    public static void Save(int x, int y, int w, int h, string file) {
        using (var bmp = new Bitmap(w, h, PixelFormat.Format32bppArgb)) {
            using (var g = Graphics.FromImage(bmp)) g.CopyFromScreen(x, y, 0, 0, new Size(w, h));
            bmp.Save(file, ImageFormat.Png);
        }
    }
    // Mean colour of each cell of a cols x rows grid over a rectangle of the screen: "r,g,b r,g,b ...".
    public static string Grid(int x, int y, int w, int h, int cols, int rows) {
        using (var bmp = new Bitmap(w, h, PixelFormat.Format32bppArgb)) {
            using (var g = Graphics.FromImage(bmp)) g.CopyFromScreen(x, y, 0, 0, new Size(w, h));
            var d = bmp.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
            var px = new byte[d.Stride * h]; Marshal.Copy(d.Scan0, px, 0, px.Length); bmp.UnlockBits(d);
            var sb = new StringBuilder();
            for (int cy = 0; cy < rows; cy++) for (int cx = 0; cx < cols; cx++) {
                int x0 = cx * w / cols, x1 = (cx + 1) * w / cols, y0 = cy * h / rows, y1 = (cy + 1) * h / rows;
                long r = 0, gg = 0, b = 0, n = 0;
                for (int yy = y0; yy < y1; yy += 2) for (int xx = x0; xx < x1; xx += 2) {
                    int o = yy * d.Stride + xx * 4; b += px[o]; gg += px[o + 1]; r += px[o + 2]; n++;
                }
                if (n == 0) n = 1;
                sb.Append(r / n).Append(',').Append(gg / n).Append(',').Append(b / n).Append(' ');
            }
            return sb.ToString().TrimEnd();
        }
    }
}
'@ }
    [void][H7aUi]::SetProcessDPIAware()
}

$VK = @{ Enter = 0x0D; Esc = 0x1B; Space = 0x20; Tab = 0x09 }
$Combo = @{ AltY = @(0x12, 0x59); AltN = @(0x12, 0x4E); CtrlV = @(0x11, 0x56); CtrlC = @(0x11, 0x43) }

function Get-ViewerWindows([string]$Path) {
    $pids = @(Get-ViewerProcs $Path | ForEach-Object { [uint32]$_.ProcessId })
    if ($pids.Count -eq 0) { return @() }
    foreach ($h in [H7aUi]::TopWindows([uint32[]]$pids)) {
        $cls = [H7aUi]::Cls($h)
        [pscustomobject]@{
            Hwnd = $h; Class = $cls; Title = [H7aUi]::Txt($h)
            Launch = ($cls -eq '#32770' -and [H7aUi]::GetDlgItem($h, 1071) -ne [IntPtr]::Zero)
        }
    }
}

function Get-SessionWindow([string]$Path) {
    Get-ViewerWindows $Path | Where-Object { -not $_.Launch -and $_.Class -eq 'JerislinkViewerClass' } | Select-Object -First 1
}

function Get-PictureRect($w, [int]$sw, [int]$sh) {
    $r = New-Object H7aUi+RECT; [void][H7aUi]::GetClientRect($w.Hwnd, [ref]$r)
    $p = New-Object H7aUi+POINT; [void][H7aUi]::ClientToScreen($w.Hwnd, [ref]$p)
    $cw = $r.R - $r.L; $ch = $r.B - $r.T
    if ($sw -gt 0 -and $sh -gt 0) {
        $s = [Math]::Min($cw / $sw, $ch / $sh); $vw = [int][Math]::Floor($sw * $s); $vh = [int][Math]::Floor($sh * $s)
        return [pscustomobject]@{ X = $p.X + [int](($cw - $vw) / 2); Y = $p.Y + [int](($ch - $vh) / 2); W = $vw; H = $vh }
    }
    return [pscustomobject]@{ X = $p.X; Y = $p.Y; W = $cw; H = $ch }
}

function Show-ViewerState([string]$Path) {
    $procs = Get-ViewerProcs $Path
    Say "h7a.viewer-state pids=$((@($procs | ForEach-Object ProcessId)) -join ',')"
    foreach ($w in Get-ViewerWindows $Path) {
        if ($w.Launch) {
            $err = [H7aUi]::Txt([H7aUi]::GetDlgItem($w.Hwnd, 1049)) -replace '\s+', ' '
            $ok = [H7aUi]::GetDlgItem($w.Hwnd, 1)
            Say "h7a.viewer-state window=launch connect_enabled=$([int][H7aUi]::IsWindowEnabled($ok)) host='$([H7aUi]::Txt([H7aUi]::GetDlgItem($w.Hwnd, 1003)))' error='$err'"
        } else {
            Say "h7a.viewer-state window=other class=$($w.Class) title='$($w.Title)'"
        }
    }
}

# Status text of the settings window after the password is set (Traditional Chinese, built
# from code points so that this file stays ASCII).
$PwSetText = -join ([char[]](0x72c0, 0x614b, 0xff1a, 0x5df2, 0x8a2d, 0x5b9a, 0x5bc6, 0x78bc))

function Invoke-Inner($d) {
    Initialize-Ui
    switch ($d.inner) {
        'shot' {
            $b = [System.Windows.Forms.SystemInformation]::VirtualScreen
            [H7aUi]::Save($b.Left, $b.Top, $b.Width, $b.Height, $d.file)
            Say "h7a.shot size=$($b.Width)x$($b.Height)"
        }
        'screen-grid' {
            $w = [H7aUi]::GetSystemMetrics(0); $h = [H7aUi]::GetSystemMetrics(1)
            $cells = [H7aUi]::Grid(0, 0, $w, $h, 8, 6)
            [IO.File]::WriteAllText($d.file, "rect=0,0,${w}x$h cells=$cells")
            Say "h7a.screen-grid screen=${w}x$h"
        }
        'clip-set' { Set-Clipboard -Value $d.text; Say "h7a.clip-set chars=$($d.text.Length)" }
        'clip-get' { $c = Get-Clipboard -Raw; Say "h7a.clip-get text='$c'" }
        'run' {
            $psi = New-Object Diagnostics.ProcessStartInfo $d.exe, $d.args
            $psi.UseShellExecute = $false
            foreach ($e in @($d.env)) { if ($e) { $k, $v = $e.Split('=', 2); $psi.EnvironmentVariables[$k] = $v } }
            if ($d.viewerEnv) {
                $psi.EnvironmentVariables['LOCALAPPDATA'] = Join-Path $ViewerDir 'local'
                $psi.EnvironmentVariables['TEMP'] = Join-Path $ViewerDir 'temp'
                $psi.EnvironmentVariables['TMP'] = Join-Path $ViewerDir 'temp'
            }
            $p = [Diagnostics.Process]::Start($psi)
            if ($p.WaitForExit([int]$d.timeoutMs)) { Say "h7a.run exit=$($p.ExitCode)" } else { Say "h7a.run error=still_running pid=$($p.Id)" }
        }
        'password-set' {
            $proc = Start-Process -FilePath $d.exe -ArgumentList '--connection-settings' -PassThru
            $main = [IntPtr]::Zero
            $deadline = (Get-Date).AddSeconds(20)
            while ((Get-Date) -lt $deadline -and $main -eq [IntPtr]::Zero) {
                Start-Sleep -Milliseconds 300
                foreach ($h in [H7aUi]::TopWindows([uint32[]]@([uint32]$proc.Id))) {
                    if ([H7aUi]::Cls($h) -eq 'JerisLinkHostConnectionSettings') { $main = $h }
                }
            }
            if ($main -eq [IntPtr]::Zero) { Say "h7a.password-set error=no_settings_window exited=$([int]$proc.HasExited)"; break }
            $pw = Get-StoredPassword
            [void][H7aUi]::SendMessageW([H7aUi]::GetDlgItem($main, 105), 0x000C, [IntPtr]::Zero, $pw)
            [void][H7aUi]::SendMessageW([H7aUi]::GetDlgItem($main, 107), 0x000C, [IntPtr]::Zero, $pw)
            $pw = $null
            $btn = [H7aUi]::GetDlgItem($main, 109)
            # WM_COMMAND (id 109, BN_CLICKED) to the window, as a click on the set button sends it.
            [void][H7aUi]::PostMessageW($main, 0x0111, [IntPtr]109, $btn)
            $status = ''
            $deadline = (Get-Date).AddSeconds(20)
            while ((Get-Date) -lt $deadline) {
                Start-Sleep -Milliseconds 500
                $status = [H7aUi]::Txt([H7aUi]::GetDlgItem($main, 103))
                if ($status -eq $PwSetText) { break }
            }
            $msg = [H7aUi]::Txt([H7aUi]::GetDlgItem($main, 128)) -replace '\s+', ' '
            [void][H7aUi]::Front($main)
            $r = New-Object H7aUi+RECT; [void][H7aUi]::GetWindowRect($main, [ref]$r)
            [H7aUi]::Save($r.L, $r.T, $r.R - $r.L, $r.B - $r.T, $d.file)
            [void][H7aUi]::PostMessageW($main, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
            [void]$proc.WaitForExit(10000)
            Say "h7a.password-set password_status_set=$([int]($status -eq $PwSetText)) password_status='$status' message='$msg' window_closed=$([int]$proc.HasExited)"
        }
        'input-target' {
            $log = Join-Path $OutDir 'input-target.log'
            $stop = Join-Path $OutDir 'input-target.stop'
            function TL([string]$s) { Add-Content -LiteralPath $log -Value ("{0} {1}" -f (Get-Date -Format 'HH:mm:ss.fff'), $s) }
            $scr = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
            $f = New-Object System.Windows.Forms.Form
            $f.Text = 'JerisLink H7a test picture'
            $f.FormBorderStyle = 'None'; $f.StartPosition = 'Manual'; $f.TopMost = $true; $f.ShowInTaskbar = $false
            $f.Bounds = $scr
            # A fixed 8x6 pattern of strong colours: easy to tell from any Windows screen.
            $colors = @('#d32f2f', '#1976d2', '#388e3c', '#fbc02d', '#7b1fa2', '#00838f', '#f57c00', '#5d4037')
            $f.Add_Paint({ param($s, $e)
                $cw = $f.ClientSize.Width / 8; $ch = $f.ClientSize.Height / 6
                for ($y = 0; $y -lt 6; $y++) { for ($x = 0; $x -lt 8; $x++) {
                    $c = [System.Drawing.ColorTranslator]::FromHtml($colors[($x + 3 * $y) % 8])
                    $br = New-Object System.Drawing.SolidBrush $c
                    $e.Graphics.FillRectangle($br, [float]($x * $cw), [float]($y * $ch), [float]$cw + 1, [float]$ch + 1); $br.Dispose()
                } }
            })
            $tb = New-Object System.Windows.Forms.TextBox
            $tb.Font = New-Object System.Drawing.Font('Consolas', 28)
            $tb.Width = [int]($scr.Width / 2); $tb.Left = [int](($scr.Width - $tb.Width) / 2)
            $tb.Top = [int]($scr.Height / 2 - 30)
            $f.Controls.Add($tb)
            $tb.Add_MouseDown({ param($s, $e) TL "target.click where=textbox button=$($e.Button) x=$($e.X) y=$($e.Y)" })
            $f.Add_MouseDown({ param($s, $e) TL "target.click where=picture button=$($e.Button) x=$($e.X) y=$($e.Y)" })
            $tb.Add_TextChanged({ TL "target.text value='$($tb.Text)'" })
            $tb.Add_KeyDown({ param($s, $e) if ($e.KeyCode -eq 'Return') { TL "target.enter value='$($tb.Text)'" } })
            $sw = [Diagnostics.Stopwatch]::StartNew()
            $t = New-Object System.Windows.Forms.Timer; $t.Interval = 500
            $t.Add_Tick({ if ($sw.Elapsed.TotalSeconds -ge $d.seconds -or (Test-Path -LiteralPath $stop)) { $t.Stop(); $f.Close() } })
            $f.Add_Shown({ $t.Start(); $f.Activate(); TL "target.ready screen=$($scr.Width)x$($scr.Height) session=$((Get-Process -Id $PID).SessionId)" })
            [System.Windows.Forms.Application]::Run($f)
            TL 'target.end'
            Say 'h7a.input-target ended'
        }
        'uac' {
            $marker = Join-Path $OutDir 'uac-marker.txt'
            # A small window of this process in front, so that the prompt opens on the secure
            # desktop at once (a background request only flashes on the taskbar).
            $f = New-Object System.Windows.Forms.Form
            $f.FormBorderStyle = 'None'; $f.StartPosition = 'Manual'; $f.ShowInTaskbar = $false; $f.TopMost = $true
            $f.Bounds = New-Object System.Drawing.Rectangle(0, 0, 2, 2)
            $f.Show(); [System.Windows.Forms.Application]::DoEvents()
            $front = [H7aUi]::Front($f.Handle)
            $psi = New-Object Diagnostics.ProcessStartInfo 'cmd.exe', "/c echo approved>`"$marker`""
            $psi.Verb = 'runas'; $psi.UseShellExecute = $true; $psi.WindowStyle = 'Hidden'
            $psi.ErrorDialog = $false; $psi.ErrorDialogParentHandle = $f.Handle
            $how = ''
            try { $p = [Diagnostics.Process]::Start($psi); $how = 'approved'; if ($p) { $p.WaitForExit(10000) | Out-Null } }
            catch {
                $ex = $_.Exception; while ($ex.InnerException) { $ex = $ex.InnerException }
                $code = if ($ex -is [ComponentModel.Win32Exception]) { $ex.NativeErrorCode } else { $ex.GetType().Name }
                $how = "not_approved($code)"
            }
            $f.Close()
            Say "h7a.uac requester_front=$([int]$front) result=$how marker=$([int](Test-Path -LiteralPath $marker))"
        }
        'lock' { Say "h7a.lock called=$([int][H7aUi]::LockWorkStation())" }
        'received' {
            # Where JerisLink puts received files: the user's Downloads folder, JerisLink.
            $dl = (New-Object -ComObject Shell.Application).NameSpace('shell:Downloads').Self.Path
            $f = Join-Path (Join-Path $dl 'JerisLink') $d.name
            if (-not (Test-Path -LiteralPath $f)) { Say "h7a.received found=0 folder='$(Join-Path $dl 'JerisLink')'"; break }
            $i = Get-Item -LiteralPath $f
            $owner = (Get-Acl -LiteralPath $f).Owner
            $hash = (Get-FileHash -LiteralPath $f -Algorithm SHA256).Hash.ToLower()
            if ($d.delete) { Remove-Item -LiteralPath $f -Force }
            Say "h7a.received found=1 file='$f' bytes=$($i.Length) owner=$owner sha256=$hash deleted=$([int][bool]$d.delete)"
        }
        'tone' {
            $rate = 48000; $n = [int]($rate * [double]$d.seconds); $amp = 2000  # about -24 dBFS, 440 Hz
            $ms = New-Object IO.MemoryStream; $bw = New-Object IO.BinaryWriter($ms)
            $bw.Write([Text.Encoding]::ASCII.GetBytes('RIFF')); $bw.Write([int](36 + $n * 4)); $bw.Write([Text.Encoding]::ASCII.GetBytes('WAVEfmt '))
            $bw.Write([int]16); $bw.Write([int16]1); $bw.Write([int16]2); $bw.Write([int]$rate); $bw.Write([int]($rate * 4)); $bw.Write([int16]4); $bw.Write([int16]16)
            $bw.Write([Text.Encoding]::ASCII.GetBytes('data')); $bw.Write([int]($n * 4))
            for ($i = 0; $i -lt $n; $i++) { $s = [int16]($amp * [math]::Sin(2 * [math]::PI * 440 * $i / $rate)); $bw.Write($s); $bw.Write($s) }
            $bw.Flush(); $ms.Position = 0
            $t0 = Get-Date
            try { (New-Object Media.SoundPlayer($ms)).PlaySync(); Say "h7a.tone played_ms=$([int]((Get-Date) - $t0).TotalMilliseconds)" }
            catch { Say "h7a.tone error='$($_.Exception.Message)'" }
        }
        'viewer-start' {
            # The user's saved viewer address: kept once, put back by viewer-stop.
            $key = 'HKCU:\Software\Jeris\Jerislink'
            $saved = Join-Path $ViewerDir 'saved-address.txt'
            if (-not (Test-Path -LiteralPath $saved)) {
                $v = (Get-ItemProperty -Path $key -Name HostIp -ErrorAction SilentlyContinue)
                $line = if ($v) { 'present=1 value=' + $v.HostIp } else { 'present=0' }
                [IO.File]::WriteAllText($saved, $line)
            }
            $psi = New-Object Diagnostics.ProcessStartInfo $d.exe, "--source-ip $($d.hostIp)"
            $psi.UseShellExecute = $false
            $psi.EnvironmentVariables['LOCALAPPDATA'] = Join-Path $ViewerDir 'local'
            $psi.EnvironmentVariables['TEMP'] = Join-Path $ViewerDir 'temp'
            $psi.EnvironmentVariables['TMP'] = Join-Path $ViewerDir 'temp'
            $p = [Diagnostics.Process]::Start($psi)
            $deadline = (Get-Date).AddSeconds(30); $launch = $null
            while ((Get-Date) -lt $deadline -and -not $launch) {
                Start-Sleep -Milliseconds 500
                $launch = Get-ViewerWindows $d.exe | Where-Object { $_.Launch -or $_.Class -eq 'JerislinkViewerClass' } | Select-Object -First 1
            }
            # Answer now, then stay with the viewer: it runs as long as this task does.
            Write-Result $d "h7a.viewer-start pid=$($p.Id) window=$(if ($launch) { if ($launch.Launch) { 'launch' } else { 'session' } } else { 'none' })"
            $p.WaitForExit()
        }
        'viewer-connect' {
            $w = Get-ViewerWindows $d.exe | Where-Object Launch | Select-Object -First 1
            if (-not $w) { Say 'h7a.viewer-connect error=no_launch_screen'; Show-ViewerState $d.exe; break }
            $dlg = $w.Hwnd; $ok = [H7aUi]::GetDlgItem($dlg, 1)
            [void][H7aUi]::SendMessageW([H7aUi]::GetDlgItem($dlg, 1003), 0x000C, [IntPtr]::Zero, [string]$d.hostIp)
            $pw = Get-StoredPassword
            [void][H7aUi]::SendMessageW([H7aUi]::GetDlgItem($dlg, 1071), 0x000C, [IntPtr]::Zero, $pw)
            $pw = $null
            # "Remember" stays off: the test password must not be saved on this PC.
            $rem = [H7aUi]::GetDlgItem($dlg, 1073)
            if ([H7aUi]::GetWindowLongPtr($rem, -21) -ne [IntPtr]::Zero) { [void][H7aUi]::SendMessageW($dlg, 0x0111, [IntPtr]1073, $rem) }
            $remOn = [H7aUi]::GetWindowLongPtr($rem, -21) -ne [IntPtr]::Zero
            if ($remOn) { Say 'h7a.viewer-connect error=remember_still_on (not connecting)'; break }
            $deadline = (Get-Date).AddSeconds(20)
            while (-not [H7aUi]::IsWindowEnabled($ok) -and (Get-Date) -lt $deadline) { Start-Sleep -Milliseconds 500 }
            [void][H7aUi]::PostMessageW($dlg, 0x0111, [IntPtr]1, $ok)
            $deadline = (Get-Date).AddSeconds(30); $sess = $null
            while ((Get-Date) -lt $deadline -and -not $sess) { Start-Sleep -Milliseconds 500; $sess = Get-SessionWindow $d.exe }
            Say "h7a.viewer-connect remember=$([int]$remOn) session_window=$([int][bool]$sess)"
            if (-not $sess) { Show-ViewerState $d.exe }
        }
        'viewer-state' { Show-ViewerState $d.exe }
        'viewer-shot' {
            $w = Get-SessionWindow $d.exe
            if (-not $w) { $w = Get-ViewerWindows $d.exe | Select-Object -First 1 }
            if (-not $w) { Say 'h7a.viewer-shot error=no_viewer_window'; break }
            $front = [H7aUi]::Front($w.Hwnd)
            $r = New-Object H7aUi+RECT; [void][H7aUi]::GetWindowRect($w.Hwnd, [ref]$r)
            [H7aUi]::Save($r.L, $r.T, $r.R - $r.L, $r.B - $r.T, $d.file)
            Say "h7a.viewer-shot window=$($w.Class) front=$([int]$front) size=$($r.R - $r.L)x$($r.B - $r.T)"
        }
        'viewer-grid' {
            $w = Get-SessionWindow $d.exe
            if (-not $w) { Say 'h7a.viewer-grid error=no_session_window'; break }
            $front = [H7aUi]::Front($w.Hwnd)
            $g = Get-PictureRect $w ([int]$d.sw) ([int]$d.sh)
            $cells = [H7aUi]::Grid($g.X, $g.Y, $g.W, $g.H, 8, 6)
            [IO.File]::WriteAllText($d.file, "rect=$($g.X),$($g.Y),$($g.W)x$($g.H) cells=$cells")
            Say "h7a.viewer-grid front=$([int]$front) picture=$($g.W)x$($g.H)"
        }
        'viewer-input' {
            $w = Get-SessionWindow $d.exe
            if (-not $w) { Say 'h7a.viewer-input error=no_session_window'; break }
            $front = [H7aUi]::Front($w.Hwnd)
            if (-not $front) { Say 'h7a.viewer-input error=viewer_not_in_front'; break }
            $n = 0
            if ($d.click) {
                $g = Get-PictureRect $w 0 0
                $n += [H7aUi]::MoveTo($g.X + [int]($g.W / 2), $g.Y + [int]($g.H / 2)); Start-Sleep -Milliseconds 150
                $n += [H7aUi]::Button($false); Start-Sleep -Milliseconds 80
                $n += [H7aUi]::Button($true); Start-Sleep -Milliseconds 300
            }
            foreach ($ch in ([string]$d.text).ToCharArray()) {
                $vk = if ($ch -ge 'a' -and $ch -le 'z') { [int][char]::ToUpper($ch) } elseif ($ch -ge '0' -and $ch -le '9') { [int]$ch } elseif ($ch -eq '-') { 0xBD } else { 0 }
                if (-not $vk) { continue }
                $n += [H7aUi]::Key([uint16]$vk, $false); Start-Sleep -Milliseconds 40
                $n += [H7aUi]::Key([uint16]$vk, $true); Start-Sleep -Milliseconds 60
            }
            foreach ($k in @($d.keys)) {
                if (-not $k) { continue }
                if ($VK.ContainsKey($k)) {
                    $n += [H7aUi]::Key([uint16]$VK[$k], $false); Start-Sleep -Milliseconds 40
                    $n += [H7aUi]::Key([uint16]$VK[$k], $true)
                } elseif ($Combo.ContainsKey($k)) {
                    $m, $key = $Combo[$k]
                    $n += [H7aUi]::Key([uint16]$m, $false); Start-Sleep -Milliseconds 40
                    $n += [H7aUi]::Key([uint16]$key, $false); Start-Sleep -Milliseconds 40
                    $n += [H7aUi]::Key([uint16]$key, $true); Start-Sleep -Milliseconds 40
                    $n += [H7aUi]::Key([uint16]$m, $true)
                } else { Say "h7a.viewer-input error=unknown_key key=$k"; continue }
                Start-Sleep -Milliseconds 200
            }
            Say "h7a.viewer-input front=$([int]$front) events_sent=$n"
        }
        'viewer-restore' {
            $saved = Join-Path $ViewerDir 'saved-address.txt'
            if (-not (Test-Path -LiteralPath $saved)) { Say 'h7a.viewer-stop address=unchanged'; break }
            $line = [IO.File]::ReadAllText($saved)
            $key = 'HKCU:\Software\Jeris\Jerislink'
            if ($line -match '^present=1 value=(.*)$') {
                if (-not (Test-Path $key)) { New-Item -Path $key -Force | Out-Null }
                Set-ItemProperty -Path $key -Name HostIp -Value $Matches[1] -Type String
                Say 'h7a.viewer-stop address=restored'
            } else {
                Remove-ItemProperty -Path $key -Name HostIp -ErrorAction SilentlyContinue
                Say 'h7a.viewer-stop address=removed (there was none before)'
            }
            Remove-Item -LiteralPath $saved -Force
        }
        default { Say "h7a.in-session error=unknown_inner inner=$($d.inner)" }
    }
}

# The result goes back to the remote shell through a file. An action that must keep running
# after it has answered (the viewer) writes it itself, early.
$script:ResultWritten = $false
function Write-Result($d, [string]$text) {
    if ($script:ResultWritten) { return }
    [IO.File]::WriteAllText("$($d.result).tmp", $text, [Text.Encoding]::UTF8)
    Move-Item -LiteralPath "$($d.result).tmp" -Destination $d.result -Force
    $script:ResultWritten = $true
}

if ($Action -eq 'in-session') {
    $d = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($Blob)) | ConvertFrom-Json
    try { $text = Invoke-Inner $d | Out-String } catch { $text = "h7a.$($d.inner) error='$($_.Exception.Message)'" }
    Write-Result $d ([string]$text)
    exit 0
}

# ======================= the remote-shell half =======================
Assert-Admin
Assert-SafeSelf

function Get-Gate {
    if (-not (Test-Path -LiteralPath $HostLog)) { return 'h7a.gate error=no_host_log' }
    $lines = @(Get-Content -LiteralPath $HostLog -Tail 4000)
    $gate = $lines | Where-Object { $_ -match 'desktop\.gate ' } | Select-Object -Last 1
    $stats = $lines | Where-Object { $_ -match ' stats size=' } | Select-Object -Last 1
    $agent = Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe'" | Where-Object { $_.CommandLine -match '--agent' } | Select-Object -First 1
    $kv = @{}
    if ($stats) { foreach ($m in [regex]::Matches($stats, '(\w+)=(\S+)')) { $kv[$m.Groups[1].Value] = $m.Groups[2].Value } }
    $counters = @(foreach ($k in 'input', 'input_fail', 'input_dropped', 'input_err', 'capture_fps', 'sent_fps') {
        "$k=$(if ($kv.ContainsKey($k)) { $kv[$k] } else { '?' })" }) -join ' '
    $statsAt = if ($stats) { $stats.Substring(0, [Math]::Min(23, $stats.Length)) } else { 'none' }
    "h7a.gate agent_pid=$(if ($agent) { $agent.ProcessId } else { 'none' }) agent_session=$(if ($agent) { $agent.SessionId } else { '-' }) stats_at='$statsAt' $counters last='$gate'"
}

switch ($Action) {
    'status' {
        Show-Console 'h7a.status'
        foreach ($s in Get-Sessions) { if ($s.Id -ne 65536) { Say "h7a.status session=$($s.Id) station=$($s.Station) state=$($s.State) user=$(if ($s.User) { $s.User } else { 'none' })" } }
        foreach ($p in Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe' OR Name='Jerislink.exe'") {
            Say "h7a.status process=$($p.Name) pid=$($p.ProcessId) session=$($p.SessionId) path='$($p.ExecutablePath)' args='$(($p.CommandLine -replace '^"[^"]*"\s*|^\S+\s*', ''))'"
        }
        $udp = @(Get-NetUDPEndpoint -LocalPort 38402 -ErrorAction SilentlyContinue)
        Say "h7a.status udp38402_in_use=$([int]($udp.Count -gt 0)) owner_pids=$((@($udp | ForEach-Object OwningProcess) | Sort-Object -Unique) -join ',')"
        Say "h7a.status password_stored=$([int](Test-Path -LiteralPath $SecretFile))"
    }
    'prepare' { $u = Initialize-Root; Say "h7a.prepare root=$Root console_user=$($u.User) sid=$($u.Sid)" }
    'password-store' {
        if (-not $Password) { throw '-Password is required' }
        [void](Initialize-Root)
        try { Add-Type -AssemblyName System.Security } catch { }  # PowerShell 7 has it already
        $plain = [Text.Encoding]::UTF8.GetBytes($Password)
        $blob = [Security.Cryptography.ProtectedData]::Protect($plain, $null, 'LocalMachine')
        [Array]::Clear($plain, 0, $plain.Length)
        [IO.File]::WriteAllBytes($SecretFile, $blob)
        Say "h7a.password-store stored=1 chars=$($Password.Length)"
    }
    'password-forget' { Remove-Item -LiteralPath $SecretFile -Force -ErrorAction SilentlyContinue; Say "h7a.password-forget stored=$([int](Test-Path -LiteralPath $SecretFile))" }
    'password-set' {
        $e = if ($Exe) { (Resolve-Path -LiteralPath $Exe).Path } else { $HostExe }
        $file = Join-Path $OutDir ('password-set-{0}.png' -f (Get-Date -Format 'HHmmss'))
        Invoke-InSession -Inner 'password-set' -Data @{ exe = $e; file = $file } -Highest -Timeout 90
        $k = Get-ItemProperty -Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost' -ErrorAction SilentlyContinue
        $set = if ($k -and ($k.PSObject.Properties.Name -contains 'PasswordSet')) { $k.PasswordSet } else { 0 }
        Say "h7a.password-set registry_password_set=$set shot=$(if (Test-Path -LiteralPath $file) { Copy-Result $file $Out } else { 'none' })"
    }
    'shot' {
        $file = Join-Path $OutDir ('shot-{0}.png' -f [guid]::NewGuid().ToString('N').Substring(0, 8))
        $r = Invoke-InSession -Inner 'shot' -Data @{ file = $file }
        Say $r
        if (Test-Path -LiteralPath $file) { Say "h7a.shot file=$(Copy-Result $file $Out)" }
    }
    'screen-grid' {
        $file = Join-Path $OutDir ('grid-{0}.txt' -f [guid]::NewGuid().ToString('N').Substring(0, 8))
        Say (Invoke-InSession -Inner 'screen-grid' -Data @{ file = $file })
        if (Test-Path -LiteralPath $file) { Say "h7a.grid $(Read-Text $file)"; Say "h7a.screen-grid file=$(Copy-Result $file $Out)" }
    }
    'grid-diff' {
        function Read-Cells([string]$f) {
            if (-not $f) { throw '-Before and -After are required' }
            $t = if ($f -match '^\s*rect=') { $f } else { Read-Text $f }
            if ($t -notmatch 'cells=(.+)$') { throw "$f is not a grid" }
            , @($Matches[1].Trim().Split(' ') | ForEach-Object { , @($_.Split(',') | ForEach-Object { [int]$_ }) })
        }
        $a = Read-Cells $Before; $b = Read-Cells $After
        if ($a.Count -ne $b.Count) { throw 'the grids have different sizes' }
        $max = 0; $sum = 0; $over = 0; $dark = $true
        for ($i = 0; $i -lt $a.Count; $i++) {
            $cell = 0
            for ($c = 0; $c -lt 3; $c++) { $cell = [Math]::Max($cell, [Math]::Abs($a[$i][$c] - $b[$i][$c])); if ($b[$i][$c] -gt 40) { $dark = $false } }
            $max = [Math]::Max($max, $cell); $sum += $cell; if ($cell -gt $Tolerance) { $over++ }
        }
        Say ("h7a.grid-diff max={0} mean={1:N1} cells_over={2} tolerance={3} same={4} after_dark={5}" -f $max, ($sum / $a.Count), $over, $Tolerance, [int]($max -le $Tolerance), [int]$dark)
    }
    'clip-set' { if (-not $Text) { throw '-Text is required' }; Say (Invoke-InSession -Inner 'clip-set' -Data @{ text = $Text }) }
    'clip-get' { Say (Invoke-InSession -Inner 'clip-get') }
    'make-file' {
        [void](Initialize-Root)
        $n = if ($Name) { $Name } else { 'h7a-test-{0}.txt' -f (Get-Date -Format 'HHmmss') }
        $f = Join-Path $OutDir $n
        [IO.File]::WriteAllText($f, "JerisLink H7a test file $n $(Get-Date -Format s)`r`n")
        Say "h7a.make-file file=$f bytes=$((Get-Item -LiteralPath $f).Length) sha256=$((Get-FileHash -LiteralPath $f -Algorithm SHA256).Hash.ToLower())"
    }
    'run' {
        if (-not $Exe) { throw '-Exe is required' }
        $e = (Resolve-Path -LiteralPath $Exe).Path
        Say (Invoke-InSession -Inner 'run' -Data @{ exe = $e; args = $Arguments; env = @($Env); viewerEnv = [bool]$ViewerEnv; timeoutMs = $TimeoutSec * 1000 } -Highest:$Elevated -Timeout ($TimeoutSec + 15))
    }
    'disconnect' {
        $c = Get-ConsoleUser
        [IO.File]::WriteAllText($LastDisc, [string]$c.Id)
        $r = Invoke-AsSystem (Join-Path $env:SystemRoot 'System32\tsdiscon.exe') "$($c.Id)"
        Start-Sleep -Seconds 3
        Say "h7a.disconnect session=$($c.Id) user=$($c.User) task_result=$r"
        Show-Console 'h7a.disconnect now'
    }
    'attach' {
        $id = $SessionId
        if ($id -lt 0) {
            if (-not (Test-Path -LiteralPath $LastDisc)) { throw 'no -SessionId and no session left by disconnect' }
            $id = [int](Read-Text $LastDisc)
        }
        $r = Invoke-AsSystem (Join-Path $env:SystemRoot 'System32\tscon.exe') "$id /dest:console"
        Start-Sleep -Seconds 3
        $c = Get-Console
        Say "h7a.attach session=$id task_result=$r on_console=$([int]($c.Id -eq $id))"
        Show-Console 'h7a.attach now'
    }
    'input-target' {
        [void](Initialize-Root)
        $log = Join-Path $OutDir 'input-target.log'
        Remove-Item -LiteralPath (Join-Path $OutDir 'input-target.stop') -Force -ErrorAction SilentlyContinue
        Remove-Task 'H7aConsole-target'
        [IO.File]::WriteAllText($log, '')
        [void](Invoke-InSession -Inner 'input-target' -Data @{ seconds = $Seconds } -Wait $false -TaskName 'H7aConsole-target' -Minutes ([math]::Ceiling($Seconds / 60) + 2))
        $deadline = (Get-Date).AddSeconds(20); $ready = $null
        while ((Get-Date) -lt $deadline -and -not $ready) { Start-Sleep -Milliseconds 500; $ready = Get-Content -LiteralPath $log | Where-Object { $_ -match 'target\.ready' } | Select-Object -First 1 }
        Say "h7a.input-target ready=$([int][bool]$ready) $ready"
    }
    'input-log' {
        $log = Join-Path $OutDir 'input-target.log'
        if (-not (Test-Path -LiteralPath $log)) { Say 'h7a.input-log error=no_log'; break }
        Get-Content -LiteralPath $log | ForEach-Object { Say "h7a.input-log $_" }
    }
    'received' {
        if (-not $Name) { throw '-Name is required' }
        Say (Invoke-InSession -Inner 'received' -Data @{ name = $Name; delete = [bool]$Delete })
    }
    'input-target-stop' {
        $log = Join-Path $OutDir 'input-target.log'
        [IO.File]::WriteAllText((Join-Path $OutDir 'input-target.stop'), 'stop')
        $deadline = (Get-Date).AddSeconds(10)
        while ((Get-Date) -lt $deadline -and -not (Get-Content -LiteralPath $log | Where-Object { $_ -match 'target\.end' })) { Start-Sleep -Milliseconds 500 }
        Remove-Task 'H7aConsole-target'
        Get-Content -LiteralPath $log | ForEach-Object { Say "h7a.input-target-stop $_" }
    }
    'uac' {
        Remove-Item -LiteralPath (Join-Path $OutDir 'uac-marker.txt') -Force -ErrorAction SilentlyContinue
        Remove-Task 'H7aConsole-uac'
        $t = Invoke-InSession -Inner 'uac' -Wait $false -TaskName 'H7aConsole-uac' -Minutes 30
        [IO.File]::WriteAllText((Join-Path $Root 'uac-result.txt'), $t.Result)
        $deadline = (Get-Date).AddSeconds(20); $c = $null
        do { Start-Sleep -Milliseconds 500; $c = Get-Console } while ((Get-Date) -lt $deadline -and -not $c.Consent)
        Start-Sleep -Seconds 2
        Say "h7a.uac prompt_open=$([int]$c.Consent)"
        Say (Get-Gate)
    }
    'uac-dismiss' {
        $c = Get-Console
        foreach ($p in @(Get-Process -Name consent -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $c.Id })) { Stop-Process -Id $p.Id -Force }
        $rf = Join-Path $Root 'uac-result.txt'
        $resultFile = if (Test-Path -LiteralPath $rf) { Read-Text $rf } else { '' }
        $deadline = (Get-Date).AddSeconds(20)
        while ((Get-Date) -lt $deadline -and $resultFile -and -not (Test-Path -LiteralPath $resultFile)) { Start-Sleep -Milliseconds 500 }
        Start-Sleep -Seconds 2
        $c = Get-Console
        Say "h7a.uac-dismiss prompt_open=$([int]$c.Consent) marker=$([int](Test-Path -LiteralPath (Join-Path $OutDir 'uac-marker.txt')))"
        if ($resultFile -and (Test-Path -LiteralPath $resultFile)) { Say (Read-Text $resultFile).TrimEnd(); Remove-Item -LiteralPath $resultFile -Force }
        Remove-Task 'H7aConsole-uac'
        Remove-Item -LiteralPath $rf -Force -ErrorAction SilentlyContinue
        Say (Get-Gate)
    }
    'lock' {
        Say (Invoke-InSession -Inner 'lock')
        Start-Sleep -Seconds 3
        Show-Console 'h7a.lock now'
        Say (Get-Gate)
    }
    'unlock' {
        $c = Get-ConsoleUser
        [IO.File]::WriteAllText($LastDisc, [string]$c.Id)
        $r1 = Invoke-AsSystem (Join-Path $env:SystemRoot 'System32\tsdiscon.exe') "$($c.Id)"
        Start-Sleep -Seconds 3
        $r2 = Invoke-AsSystem (Join-Path $env:SystemRoot 'System32\tscon.exe') "$($c.Id) /dest:console"
        Start-Sleep -Seconds 5
        $now = Get-Console
        Say "h7a.unlock session=$($c.Id) disconnect_result=$r1 attach_result=$r2 on_console=$([int]($now.Id -eq $c.Id)) still_locked=$([int]$now.LogonUi)"
        Show-Console 'h7a.unlock now'
    }
    'tone' { Say (Invoke-InSession -Inner 'tone' -Data @{ seconds = [math]::Min($Seconds, 30) } -Timeout 60) }
    'gate' { Say (Get-Gate) }
    'viewer-start' {
        if (-not $HostIp) { throw '-HostIp is required' }
        $e = Get-StagedViewer
        if (Get-ViewerProcs $e) { throw "a viewer from $e is already running (viewer-stop first)" }
        Remove-Task 'H7aConsole-viewer'
        $udp = @(Get-NetUDPEndpoint -LocalPort 38402 -ErrorAction SilentlyContinue)
        if ($udp.Count) {
            $owners = @($udp | ForEach-Object { $p = Get-Process -Id $_.OwningProcess -ErrorAction SilentlyContinue; "$($_.OwningProcess):$(if ($p) { $p.ProcessName } else { '?' })" }) -join ','
            throw "UDP port 38402 is in use on this PC ($owners): another JerisLink viewer is connected here. Wait until it is free; do not stop it."
        }
        # The task stays running with the viewer (up to 4 hours); viewer-stop ends both.
        Say (Invoke-InSession -Inner 'viewer-start' -Data @{ exe = $e; hostIp = $HostIp } -TaskName 'H7aConsole-viewer' -Minutes 240 -Keep -Timeout 45)
    }
    'viewer-connect' {
        if (-not $HostIp) { throw '-HostIp is required' }
        Say (Invoke-InSession -Inner 'viewer-connect' -Data @{ exe = (Get-StagedViewer); hostIp = $HostIp } -Timeout 120)
    }
    'viewer-state' { Say (Invoke-InSession -Inner 'viewer-state' -Data @{ exe = (Get-StagedViewer) }) }
    'viewer-shot' {
        $file = Join-Path $OutDir ('viewer-{0}.png' -f [guid]::NewGuid().ToString('N').Substring(0, 8))
        Say (Invoke-InSession -Inner 'viewer-shot' -Data @{ exe = (Get-StagedViewer); file = $file })
        if (Test-Path -LiteralPath $file) { Say "h7a.viewer-shot file=$(Copy-Result $file $Out)" }
    }
    'viewer-grid' {
        $file = Join-Path $OutDir ('vgrid-{0}.txt' -f [guid]::NewGuid().ToString('N').Substring(0, 8))
        Say (Invoke-InSession -Inner 'viewer-grid' -Data @{ exe = (Get-StagedViewer); file = $file; sw = $SourceWidth; sh = $SourceHeight })
        if (Test-Path -LiteralPath $file) { Say "h7a.grid $(Read-Text $file)"; Say "h7a.viewer-grid file=$(Copy-Result $file $Out)" }
    }
    'viewer-input' {
        Say (Invoke-InSession -Inner 'viewer-input' -Data @{ exe = (Get-StagedViewer); click = [bool]$Click; text = [string]$Text; keys = @($Keys) })
    }
    'viewer-stop' {
        $e = Get-StagedViewer
        Remove-Task 'H7aConsole-viewer'
        foreach ($p in Get-ViewerProcs $e) { Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue; Say "h7a.viewer-stop stopped pid=$($p.ProcessId)" }
        if (Get-Console | Where-Object User) { Say (Invoke-InSession -Inner 'viewer-restore') } else { Say 'h7a.viewer-stop error=nobody_signed_in address_not_restored' }
    }
    'cleanup' {
        foreach ($t in @(Get-ScheduledTask -TaskName 'H7aConsole-*' -ErrorAction SilentlyContinue)) { Remove-Task $t.TaskName; Say "h7a.cleanup removed_task=$($t.TaskName)" }
        $v = Join-Path (Split-Path -Parent $Self) 'Jerislink.exe'
        if (Test-Path -LiteralPath $v) {
            foreach ($p in Get-ViewerProcs $v) { Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue; Say "h7a.cleanup stopped_viewer=$($p.ProcessId)" }
            if ((Test-Path -LiteralPath (Join-Path $ViewerDir 'saved-address.txt')) -and (Get-Console | Where-Object User)) { Say (Invoke-InSession -Inner 'viewer-restore') }
        }
        Remove-Item -LiteralPath $SecretFile -Force -ErrorAction SilentlyContinue
        if (Test-Path -LiteralPath $OutDir) {
            Get-ChildItem -LiteralPath $OutDir -Filter 'result-*' -Force | Remove-Item -Force
            Remove-Item -LiteralPath (Join-Path $OutDir 'input-target.stop') -Force -ErrorAction SilentlyContinue
        }
        Remove-Item -LiteralPath (Join-Path $Root 'uac-result.txt') -Force -ErrorAction SilentlyContinue
        Say "h7a.cleanup password_stored=$([int](Test-Path -LiteralPath $SecretFile)) kept=$Root"
    }
}
