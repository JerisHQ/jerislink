<#
.SYNOPSIS
  H7a hand-test helper: console-session actions for a tester that has only an
  elevated remote shell (for example OpenSSH) on <test-host> and <viewer-machine>.

.DESCRIPTION
  Used by docs/h7a-service-runbook.md, Steps 3.2-3.5 and Section 4. Disposable
  test machines only. Run it from an elevated PowerShell (Windows PowerShell 5.1
  or PowerShell 7) from a folder only SYSTEM, Administrators and TrustedInstaller may
  change, with nothing in it anyone else may change and no links (checked at every run)
  (the runbook stages it in "%ProgramFiles%\JerisLinkHostStage" on <test-host>
  and "%ProgramFiles%\JerisLinkViewerStage" on <viewer-machine>): it refuses to
  run from anywhere else.

  A remote shell has no desktop. Actions that need one (screenshots, windows,
  keyboard and mouse, clipboard, sign-out) run this script again inside the
  console session, as the user signed in there, through a temporary scheduled
  task (named H7aConsole-<run>); the result comes back to the remote shell.

  Files: "%ProgramData%\JerisLinkH7aTest" with "out" (results, copies of
  screenshots, grids and logs), "secret" (the stored test password) and "runs".
  All of them are for SYSTEM and Administrators only. Each in-session run gets
  its own new folder in "runs" with its own access list, and the task works in
  it: a run at the user's normal level may change only its own folder; an
  elevated run's folder stays SYSTEM and Administrators only, so the console
  user's unelevated programs cannot change what it reads or writes. A run's task
  and folder are removed when it ends, also after a failure or a timeout (runs
  that keep going, such as the viewer, when they are stopped). Before anything
  runs, run folders of another console user and finished runs are removed, and
  the folders' access lists are written again from scratch, so no entry for an
  earlier console user stays. -Out copies a result to your own path.
  make-file's test files go to "%ProgramData%\JerisLinkH7aFiles" instead:
  SYSTEM and Administrators may change it, the console user may only read it.
  It is made with that access list in one step; one that is there already is
  reused or removed only when it is no link, is owned by SYSTEM or
  Administrators, has a protected access list and nobody else may change it.
  It is outside "JerisLinkH7aTest" because the host reads a file to send with
  the console user's own unelevated rights, and those must be able to open
  every folder from the drive down to the file.

  Every action prints "h7a.<action> key=value ..." lines. A line with
  "error=" means the action did not do what it says; the runbook says what to
  record then.

  Actions (both machines):
    status                      last start of Windows, the service's pid, console session, its user,
                                sign-in screen / lock (LogonUI), UAC prompt (consent.exe), JerisLink
                                processes, automatic sign-in state, runs
    stage-check                 check this script's folder and everything in it (the staged builds
                                too): no links, and nobody but SYSTEM, Administrators and
                                TrustedInstaller may change any of it. Every action checks this first
    prepare                     make %ProgramData%\JerisLinkH7aTest and JerisLinkH7aFiles for the
                                console user and print the access lists of their folders
    password-store [-SecurePassword s]
                                keep the throwaway test password (DPAPI, this machine only;
                                never printed). Without -SecurePassword it asks once (not
                                shown). There is no plain-text -Password: a password on a
                                command line ends up in the process list and the history
    password-forget             delete it
    shot -Out f.png             screenshot of the console session's desktop
    screen-grid -Out f.txt      8x6 mean colours of the primary screen
    grid-diff -Before a -After b [-Tolerance n]
                                compare two grids (files, or the "rect=... cells=..." text the
                                grid actions print): largest cell difference, same=1 when it is
                                <= n (default 12); after_dark=1 when every cell of -After is dark
    clip-set -Text t | clip-get the console user's clipboard (text)
    run -Exe e [-Arguments a] [-Elevated] [-Env 'N=V'] [-ViewerEnv] [-TimeoutSec n]
                                run a program in the console session (working folder: the run's
                                folder), return its exit code; after -TimeoutSec (default 60) it is
                                ended with what it started (error=timeout)
    make-file -Name n           a small test file the console user may read, in
                                %ProgramData%\JerisLinkH7aFiles (prints its path and SHA-256)
    received -Name n [-Delete]  a file JerisLink received for the console user (Downloads\JerisLink):
                                size, owner, SHA-256; -Delete removes it afterwards
    signout                     sign the console user out: ExitWindowsEx(EWX_LOGOFF), called in that
                                user's own session (a user may always sign itself out). The console
                                then shows the sign-in screen with nobody signed in
    autologon -User u [-SecurePassword s] [-Restart]
                                arm one automatic sign-in of u (a local account, or DOMAIN\u).
                                Without -SecurePassword it asks for u's password once (not shown);
                                the password stays in memory only, is checked with a test sign-in
                                (LogonUser) before anything changes, and goes only into the LSA
                                secret Windows reads for that sign-in (never printed, never on
                                disk). Order: a marker (HKLM\SOFTWARE\JerisLinkH7aTest), then the
                                SYSTEM task that clears it again (at u's sign-in; 5 minutes after
                                the next start in case u is not signed in; and 10 minutes from now
                                (until=) in case this start goes on, a restart cancelled with
                                shutdown /a or never made, then every minute until it reads back
                                cleared), then the password and
                                AutoAdminLogon=1. A failure at any step, a failed restart
                                or Ctrl+C included, clears it again at once (and puts back the
                                user name the sign-in screen showed). Windows signs u in at the next
                                start only, not after a sign-out (-Restart: restart in 10 s; without
                                it, restart before until=). It refuses when an automatic sign-in it
                                did not arm is set up: AutoAdminLogon=1, a stored password, or an
                                AutoLogonCount (one that was there before is never overwritten)
    autologon-off               clear it now: delete the stored password (LSA secret and registry
                                value), AutoAdminLogon=0, remove AutoLogonCount, read it all back;
                                only when it reads back cleared, remove the task and the marker
                                (otherwise error=not_cleared and exit code 1, and both stay so it
                                is tried again). Each run writes out\autologon-off-<time>.txt and
                                keeps only the newest 10; a record it cannot write does not keep
                                the task (error=record_not_written). When the oldest cannot be
                                removed, or another run keeps the record lock over 10 seconds,
                                it writes none and still clears (record_rotation_failed). With
                                neither the marker nor the task (nothing this helper armed) it
                                changes nothing: skipped=not_armed_by_this_helper, and
                                autologon_not_from_this_helper=1 when one is set up (left as it is)
    autologon-check             read it back, change nothing: cleared=1 (exit code 0) only when
                                no password is stored (LSA secret or registry value),
                                AutoAdminLogon is not 1, no AutoLogonCount is left, and the task
                                and the marker are gone;
                                otherwise cleared=0 (exit code 1). The task is what tries again:
                                a marker left without it (task removed by hand) is cleared only by
                                autologon-off or cleanup (no_task_to_retry=1)
    cleanup [-All]              stop and remove the H7aConsole-* tasks and the run folders, the
                                viewer this helper started (its saved address put back), the test
                                files (%ProgramData%\JerisLinkH7aFiles, files=0 once gone) and the
                                stored password; clear an automatic sign-in this helper armed
                                (task or marker left), as autologon-off. -All also
                                removes %ProgramData%\JerisLinkH7aTest (copy "out" first). When
                                that automatic sign-in is not cleared (its task or marker left):
                                armed_autologon_left=1 and exit code 1; then keep this script's
                                folder (the task runs it). Otherwise armed_autologon_left=0. An
                                automatic sign-in or AutoLogonCount it did not arm is left as it is
                                (autologon_not_from_this_helper=1). Either folder is removed (or
                                anything in it) only when this helper made it and nobody else may
                                change it; anything else of that name (a link, a file, another
                                folder) is left as it is: root_left=1 or files_left=1 with error=

  <test-host> only:
    password-set [-Exe e]       open JerisLinkHost.exe --connection-settings (elevated, in the
                                console session), type the stored password into both boxes,
                                press the set button, screenshot, close the window
    input-target -Seconds n [-Moving]
                                full-screen test picture with a text box that logs clicks and
                                typing (target.ready ... front=1: it is in front, input reaches
                                it; target.key down|up vk=<n> ago=<ms> for every key that
                                reaches it, ago: how long before the line its key message was
                                made;
                                target.text value='<the last 64 characters>'; target.focus=0
                                when another window takes the focus from it, target.focus=1 when
                                it has it again; target.lock when it made `lock`'s call); input-log prints
                                the log so far, input-target-stop ends it and prints the log
                                (saved in out\target-<time>-input-target.log).
                                -Moving: a white block 8 px high runs along the top edge, redrawn
                                about every 15 ms, so the picture changes all the time
                                (target.ready ... moving=1), except while `lock` holds it still
                                (target.still=1 ... target.still=0 in the log)
    uac                         ask for elevation from the console user's own desktop: a UAC
                                prompt on the secure desktop. Approval would write
                                uac-marker.txt (it must never appear)
    uac-dismiss                 end the UAC prompt (stops consent.exe) and report the result
    lock [-Moving] [-ViaTask]   lock the console session (LockWorkStation): first
                                h7a.lock marker host_log_lines=<n> service_log_lines=<m> (the lines
                                in host.log and service.log before the call, -1 when there is no
                                such file), then h7a.lock picture_still=<0|1> group=<still|moving>
                                and h7a.lock called=<0|1>
                                at=<local time just before the call, yyyy-MM-ddTHH:mm:ss.fff>
                                via=<picture|task>. With input-target running, the test picture
                                makes the call itself (via=picture; target.lock in its log): no
                                new process, and so no console window that could take the focus
                                and the viewer's keys from the picture, starts in the session
                                while the viewer types over the call. No answer from it within
                                5 s: h7a.lock called=0 via=picture error=no_answer. Without a
                                running picture, or with -ViaTask (to see that window's effect
                                on the picture's focus), a task in the session makes the call
                                (via=task).
                                With input-target running, its picture stands still from about
                                0.5 s before the call until about 3 s after it (picture_still=1;
                                keys reaching it do not change the text then, but their key down
                                and key up are still logged), so the desktop
                                itself does not change then and a frame handed out after the
                                call can only come from the lock. -Moving: the picture is not
                                held still (group=moving, picture_still=0)
    lock-check [-LockCalledAt t [-Moving]] -HostLogLines n -ServiceLogLines m
                                one lock, judged from host.log and service.log after the marker
                                (the lines `lock` counted): the first capture=paused desktop.gate
                                line (ms after the call, its input_desktop, why, locked,
                                lock_screen), whether the input desktop went to Winlogon and
                                whether locked=1 or lock_screen=1 was set by the time it was
                                Default again, capture=on lines, frames handed out after the call
                                (capture_last, capture_total), the stats lines while locked, and
                                the viewer's input (input= must not move, input_fail= must). Up to
                                the first unlock event, or the end of the log. Without
                                -LockCalledAt it counts from the first lock event after the marker
                                (a lock made at the console, Win+L). With -LockCalledAt it also
                                reads the test picture's log: a frame after the call is FAIL
                                only when the picture stood still from 250 ms before the call
                                until the gate closed (-Moving: the group whose picture never
                                stood still; a frame after the lock event is FAIL in both), and
                                every key Windows took while the viewer typed over the call
                                (viewer-stream) must have reached the picture. After an unlock
                                the gate must open again (capture=on, input=on). Prints
                                h7a.lock-check verdict=<PASS|FAIL|NOT_VERIFIED> fail=<..> not_verified=<..>
                                and the details; changes nothing
    still-on                    hold the running test picture still, as `lock` does but without
                                locking: h7a.still-on picture_still=<0|1> (1: the hold is in
                                place; it lasts until still-off, or until `lock` ends it). Only a
                                picture started with -Moving logs it (target.still=1)
    still-off                   end that hold: h7a.still-off removed=<0|1>
    key-count [-Moving]         the last burst of typing (keys less than 1.5 s apart) in the test
                                picture's log, against the input Windows took meanwhile (the
                                host.log stats lines from just before the first key to just after
                                the last): every key down must have its key up, Windows' input=
                                must move by key downs plus key ups, and the text must not change
                                while the picture is held still (-Moving: the picture is not held
                                still and the text must change). Prints
                                h7a.key-count verdict=<PASS|FAIL|NOT_VERIFIED> fail=<..> not_verified=<..>
                                and the counts; changes nothing
    tone -Seconds n             a quiet test tone on the default output
    gate                        the running agent (pid, session, start) and what it wrote to host.log,
                                counted from its own agent.identity line (the last one, in its
                                session, not older than the process; error=no_identity when there
                                is none yet): that line, its last desktop.gate line (none when it
                                has only seen the user's own desktop: the gate logs changes only)
                                and the input and frame counters of its last stats line; last= is
                                the last desktop.gate line of any agent. Supporting only: the
                                viewer's picture and input-log show what the agent does

  <viewer-machine> only:
    viewer-start -HostIp ip [-Exe e]  start the viewer in the console session (default: the
                                Jerislink.exe next to this script) with its own LOCALAPPDATA and
                                TEMP in its run folder; the user's saved viewer address is kept and
                                put back by viewer-stop. It runs at most 4 hours
    viewer-connect -HostIp ip   fill the launch screen (stored password, Remember off), Connect
    viewer-state                the viewer's windows
    viewer-shot -Out f.png      screenshot of the viewer window only
    viewer-grid -Out f.txt [-SourceWidth w -SourceHeight h]
                                8x6 mean colours of the picture in the viewer window
    viewer-input [-Click] [-Text abc] [-Keys Enter,Esc,Space,Tab,AltY,AltN,CtrlV,CtrlC]
                                bring the viewer to the front, click the middle of its picture,
                                type (a-z 0-9 and -) and press keys: they go to the host. With
                                nothing else it only brings the viewer to the front
    viewer-stream -Seconds n    bring the viewer to the front once and, after 2 s, type a letter
                                (A to Z in turn) every 100 ms for n seconds (5 to 120) or until
                                viewer-stream-stop; it stops if the viewer leaves the front
                                (h7a.viewer-stream ready=1 stream.ready front=1 ...)
    viewer-stream-stop          end viewer-stream; prints its log without the key lines, then
                                key_lines= first_key= last_key= and file= (saved in
                                out\stream-<time>-viewer-stream.log)
    viewer-stop                 close the viewer this helper started and put the saved address back

  Example:
    & "$env:ProgramFiles\JerisLinkHostStage\h7a-console.ps1" status
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [ValidateSet('status', 'stage-check', 'prepare', 'password-store', 'password-forget', 'password-set', 'shot',
        'screen-grid', 'grid-diff', 'clip-set', 'clip-get', 'run', 'make-file', 'signout', 'autologon',
        'autologon-off', 'autologon-check', 'input-target', 'input-target-stop', 'uac', 'uac-dismiss', 'lock', 'lock-check',
        'still-on', 'still-off', 'key-count', 'tone', 'gate',
        'viewer-start', 'viewer-connect', 'viewer-state', 'viewer-shot', 'viewer-grid', 'viewer-input',
        'viewer-stream', 'viewer-stream-stop', 'viewer-stop', 'input-log', 'received', 'cleanup', 'in-session')]
    [string]$Action,
    [string]$Out,
    [string]$Exe,
    [string]$Arguments = '',
    [string]$HostIp,
    [string]$Text,
    [string[]]$Keys,
    [switch]$Click,
    [int]$Seconds = 600,
    [int]$TimeoutSec = 60,
    [switch]$Elevated,
    [string[]]$Env,
    [switch]$ViewerEnv,
    [string]$Before,
    [string]$After,
    [int]$Tolerance = 12,
    [string]$Name,
    [int]$SourceWidth = 0,
    [int]$SourceHeight = 0,
    [switch]$Delete,
    [string]$User,
    [Security.SecureString]$SecurePassword,
    [switch]$Restart,
    [switch]$All,
    [switch]$Moving,
    [switch]$ViaTask,
    [string]$LockCalledAt = '',
    [int]$HostLogLines = -1,
    [int]$ServiceLogLines = -1,
    # internal: the in-session half, and the sign-in task of autologon
    [string]$Blob,
    [switch]$AtSignIn
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2

$Root = Join-Path $env:ProgramData 'JerisLinkH7aTest'
$OutDir = Join-Path $Root 'out'
$SecretDir = Join-Path $Root 'secret'
$RunsDir = Join-Path $Root 'runs'
$FilesDir = Join-Path $env:ProgramData 'JerisLinkH7aFiles'
$SecretFile = Join-Path $SecretDir 'test-password.bin'
$SavedAddr = Join-Path $Root 'viewer-saved-address.txt'
$SavedRx = '^(present=0|present=1 value=[0-9A-Za-z.:\-]*)$'
$HostDir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$HostExe = Join-Path $HostDir 'JerisLinkHost.exe'
$HostLog = Join-Path $HostDir 'host.log'
$SvcLog = Join-Path $HostDir 'service.log'
$Ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$Self = $PSCommandPath
$Winlogon = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
$AutoOffTask = 'H7aConsole-autologon-off'
# The task also clears an automatic sign-in this many minutes after it was armed if the PC has not
# restarted by then (a restart cancelled with shutdown /a, or never made), and tries again every
# $AutoOffRetryMinutes after that until it reads back cleared (the task is removed then).
$AutoOffMinutes = 10
$AutoOffRetryMinutes = 1
# Each autologon-off run writes its result to its own out\autologon-off-<time>.txt; only the newest
# this many are kept, so a clear that keeps failing, tried again every minute, cannot fill the disk.
$AutoOffRecordsKept = 10
# A run by hand and the task's run can overlap: making room, counting and creating the result file
# happen under this lock across processes, so two runs cannot both take the last place.
$AutoOffRecordLock = 'Global\JerisLinkH7aAutoOffRecord'
$AutoOffRecordLockSeconds = 10
# Set by New-AutologonRecord when it could not make room under $AutoOffRecordsKept, or did not get
# the lock in time: no result file is written then (error=record_rotation_failed); the clear and the
# task removal go on all the same.
$script:AutoOffRecordFull = $false
# Set before anything else of an automatic sign-in, removed last: what this helper armed.
$MarkerKey = 'HKLM:\SOFTWARE\JerisLinkH7aTest'
$MarkerName = 'AutologonArmed'
$SidSystem = 'S-1-5-18'
$SidAdmins = 'S-1-5-32-544'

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

# A folder made with its access list in the same call (CreateDirectoryW with a security
# descriptor), so that it never has the one it would inherit from %ProgramData% first.
if (-not ('H7aDir' -as [type])) { Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class H7aDir {
    [StructLayout(LayoutKind.Sequential)] struct SecurityAttributes { public int Length; public IntPtr Descriptor; public int Inherit; }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool CreateDirectoryW(string path, ref SecurityAttributes sa);
    // 0, or the Win32 error (183: something of that name is there already; nothing is changed then).
    public static int Create(string path, byte[] descriptor) {
        GCHandle h = GCHandle.Alloc(descriptor, GCHandleType.Pinned);
        try {
            SecurityAttributes sa = new SecurityAttributes();
            sa.Length = Marshal.SizeOf(typeof(SecurityAttributes));
            sa.Descriptor = h.AddrOfPinnedObject();
            sa.Inherit = 0;
            return CreateDirectoryW(path, ref sa) ? 0 : Marshal.GetLastWin32Error();
        } finally { h.Free(); }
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
$AdminSids = @($SidSystem, $SidAdmins, 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')
# WriteData/AddFile, AppendData/AddSubdirectory, WriteEA, DeleteChild, WriteAttributes, Delete,
# WRITE_DAC, WRITE_OWNER, GENERIC_ALL, GENERIC_WRITE
$WriteMask = [int64]0x500D0156
# ReadData/ListDirectory, GENERIC_READ, GENERIC_ALL (for the password file of autologon)
$ReadMask = [int64]0x1 -bor [int64]2147483648 -bor [int64]0x10000000
# Not a link, owner SYSTEM, Administrators or TrustedInstaller, and no Allow entry for anyone else
# with a right in $Mask. Inherit-only entries count too (they go to what is made inside), except
# CREATOR OWNER, which becomes the owner of each new item (checked on that item).
function Get-PathProblem([string]$Path, [int64]$Mask = $WriteMask) {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { return "$Path is a link (reparse point)" }
    $acl = Get-Acl -LiteralPath $Path
    $owner = $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value
    if ($AdminSids -notcontains $owner) { return "$Path is owned by $owner" }
    foreach ($ace in $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
        if ($ace.AccessControlType -ne 'Allow') { continue }
        $sid = $ace.IdentityReference.Value
        if ($AdminSids -contains $sid -or $sid -eq 'S-1-3-0') { continue }
        if (([int64]$ace.FileSystemRights -band $Mask) -ne 0) { return "$Path`: $sid has $($ace.FileSystemRights)" }
    }
    return $null
}
# A staging folder and everything in it (this script, the builds next to it): every folder and
# file passes Get-PathProblem; the folders above it are no links, and below the drive root also
# pass it.
function Get-StageProblem([string]$Dir) {
    $full = [IO.Path]::GetFullPath($Dir)
    for ($p = Split-Path -Parent $full; $p; $p = Split-Path -Parent $p) {
        $i = Get-Item -LiteralPath $p -Force
        if ($i.Attributes -band [IO.FileAttributes]::ReparsePoint) { return "$p is a link (reparse point)" }
        if (Split-Path -Parent $p) { $bad = Get-PathProblem $p; if ($bad) { return $bad } }
    }
    return Get-TreeProblem $full
}
# A folder and everything in it (counted in $script:StageItems): every folder and file passes
# Get-PathProblem, so nobody but SYSTEM, Administrators and TrustedInstaller can change any of
# it, and nothing in it can turn into a link while it is read or removed.
function Get-TreeProblem([string]$Dir) {
    $todo = New-Object 'Collections.Generic.Queue[string]'
    $todo.Enqueue([IO.Path]::GetFullPath($Dir)); $script:StageItems = 0
    while ($todo.Count) {
        $x = $todo.Dequeue(); $script:StageItems++
        $bad = Get-PathProblem $x
        if ($bad) { return $bad }
        if ((Get-Item -LiteralPath $x -Force).PSIsContainer) { foreach ($c in @(Get-ChildItem -LiteralPath $x -Force)) { $todo.Enqueue($c.FullName) } }
    }
    return $null
}
function Assert-SafeSelf {
    $bad = Get-StageProblem (Split-Path -Parent $Self)
    if ($bad) { throw "refusing to run: $bad. Stage this script in a folder only SYSTEM and Administrators may change (see the runbook)." }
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

function Get-Sid([string]$Account) { ([Security.Principal.NTAccount]$Account).Translate([Security.Principal.SecurityIdentifier]).Value }

function Invoke-Icacls([string[]]$a) {
    $o = & icacls.exe @a 2>&1
    if ($LASTEXITCODE -ne 0) { throw "icacls $($a -join ' ') exit $LASTEXITCODE`: $o" }
}

function Test-Link($Item) { [bool]($Item.Attributes -band [IO.FileAttributes]::ReparsePoint) }

# Delete a file or folder tree without ever following a link: a junction or symbolic link
# found on the way is removed itself, never what it points to.
function Remove-Tree([string]$Path) {
    $i = Get-Item -LiteralPath $Path -Force -ErrorAction SilentlyContinue
    if (-not $i) { return }
    if (Test-Link $i) {
        if ($i.PSIsContainer) { [IO.Directory]::Delete($i.FullName, $false) } else { [IO.File]::Delete($i.FullName) }
        return
    }
    if ($i.PSIsContainer) {
        foreach ($c in @(Get-ChildItem -LiteralPath $i.FullName -Force)) { Remove-Tree $c.FullName }
        [IO.Directory]::Delete($i.FullName, $false)
    } else {
        if ($i.Attributes -band [IO.FileAttributes]::ReadOnly) { $i.Attributes = $i.Attributes -band (-bnot [IO.FileAttributes]::ReadOnly) }
        [IO.File]::Delete($i.FullName)
    }
}

# A folder's whole access list, written from scratch (nothing inherited, no other entries):
# owner Administrators, full control for SYSTEM and Administrators, and optionally one user.
function New-DirSecurity([string]$UserSid = '', [string]$UserRights = 'Modify') {
    $acl = New-Object Security.AccessControl.DirectorySecurity
    $acl.SetAccessRuleProtection($true, $false)
    $acl.SetOwner([Security.Principal.SecurityIdentifier]$SidAdmins)
    $inh = [Security.AccessControl.InheritanceFlags]'ContainerInherit, ObjectInherit'
    $none = [Security.AccessControl.PropagationFlags]::None
    $sids = @(@($SidSystem, 'FullControl'), @($SidAdmins, 'FullControl'))
    if ($UserSid) { $sids += , @($UserSid, $UserRights) }
    foreach ($s in $sids) {
        $acl.AddAccessRule((New-Object Security.AccessControl.FileSystemAccessRule(
            [Security.Principal.SecurityIdentifier]$s[0], [Security.AccessControl.FileSystemRights]$s[1], $inh, $none, 'Allow')))
    }
    return $acl
}
function Set-DirAcl([string]$Path, [string]$UserSid = '', [string]$UserRights = 'Modify') {
    Set-Acl -LiteralPath $Path -AclObject (New-DirSecurity $UserSid $UserRights)
}

# Makes the folder $Path with that access list in one step: it never has the access list of
# %ProgramData% (where every user may add files and folders), not even for a moment. $true: made
# now; $false: something of that name was there already, and nothing was changed.
function New-ProtectedDir([string]$Path, [string]$UserSid = '', [string]$UserRights = 'Modify') {
    [byte[]]$sd = (New-DirSecurity $UserSid $UserRights).GetSecurityDescriptorBinaryForm()
    $err = [H7aDir]::Create($Path, $sd)
    if ($err -eq 0) { return $true }
    if ($err -eq 183) { return $false }
    throw "could not make $Path (Win32 error $err)"
}

# A folder of this helper in %ProgramData%, as the helper leaves it: a folder and no link, owner
# SYSTEM, Administrators or TrustedInstaller, its access list protected (nothing inherited from
# %ProgramData%), and no entry that lets anyone else add, change or delete anything in it
# (Get-PathProblem). $null, or what is wrong. Only then may the helper reuse it, look inside or
# remove what is in it: a folder of that name made by anyone else, or one another user may still
# change, is left alone.
function Get-ManagedDirProblem([string]$Path) {
    $bad = Get-PathProblem $Path
    if ($bad) { return $bad }
    if (-not (Get-Item -LiteralPath $Path -Force).PSIsContainer) { return "$Path is a file" }
    $acl = Get-Acl -LiteralPath $Path
    if (-not $acl.AreAccessRulesProtected) { return "$Path takes entries from its parent folder (access list not protected)" }
    foreach ($a in $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
        if ($a.IsInherited) { return "$Path has an inherited entry for $($a.IdentityReference.Value)" }
    }
    return $null
}

# Empties a folder Get-ManagedDirProblem passed, never following a link: a link is removed
# itself; a folder only when it and everything in it pass Get-TreeProblem (else this throws and
# leaves it); a file is removed, and with -KeepFiles only when someone else owns it or may
# change it, or it has another name (hard link). Removing a file removes only that name.
function Clear-ManagedDir([string]$Dir, [switch]$KeepFiles) {
    foreach ($c in @(Get-ChildItem -LiteralPath $Dir -Force)) {
        if (Test-Link $c) {
            if ($c.PSIsContainer) { [IO.Directory]::Delete($c.FullName, $false) } else { [IO.File]::Delete($c.FullName) }
        } elseif ($c.PSIsContainer) {
            $bad = Get-TreeProblem $c.FullName
            if ($bad) { throw "$bad; delete $($c.FullName) by hand" }
            Remove-Tree $c.FullName
        } elseif (-not $KeepFiles -or (Get-PathProblem $c.FullName) -or ($c.PSObject.Properties['LinkType'] -and $c.LinkType)) {
            Remove-Tree $c.FullName
        }
    }
}

# Removes a folder of this helper in %ProgramData% (cleanup), only when Get-ManagedDirProblem
# passes (a folder this helper made, that nobody else may change), emptied by Clear-ManagedDir.
# Anything else of that name (a link, a file, a folder someone else made or may change) is left
# as it is, and nothing in it is read or removed. '' when it is gone, else why it was left.
# -CheckOnly: only the checks, nothing removed ('' when it is not there, or would be removed).
function Remove-ManagedDir([string]$Path, [switch]$CheckOnly) {
    $i = Get-Item -LiteralPath $Path -Force -ErrorAction SilentlyContinue
    if (-not $i) { return '' }
    if (Test-Link $i) { return "$Path is a link (reparse point)" }
    if (-not $i.PSIsContainer) { return "$Path is a file" }
    $bad = try { Get-ManagedDirProblem $Path } catch { "$Path could not be checked: $($_.Exception.Message)" }
    if ($bad) { return $bad }
    if ($CheckOnly) { return '' }
    try {
        Clear-ManagedDir $Path
        [IO.Directory]::Delete($Path, $false)
    } catch { return $_.Exception.Message }
    return ''
}

function Get-AclText([string]$Path) {
    $acl = Get-Acl -LiteralPath $Path
    $aces = @(foreach ($a in $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
        "$($a.IdentityReference.Value):$($a.AccessControlType):$(([string]$a.FileSystemRights) -replace ', ', '+')$(if ($a.IsInherited) { ':inherited' })" })
    "owner=$($acl.GetOwner([Security.Principal.SecurityIdentifier]).Value) protected=$([int]$acl.AreAccessRulesProtected) aces=$($aces -join ',')"
}

# A file in a run folder, only if neither it nor its folder is a link and it has no other
# name (hard link): the console user may change a normal-level run folder.
function Get-RunFile([string]$Path) {
    $dir = Get-Item -LiteralPath (Split-Path -Parent $Path) -Force -ErrorAction SilentlyContinue
    if (-not $dir -or (Test-Link $dir)) { return $null }
    $i = Get-Item -LiteralPath $Path -Force -ErrorAction SilentlyContinue
    if (-not $i -or $i.PSIsContainer -or (Test-Link $i)) { return $null }
    if ($i.PSObject.Properties['LinkType'] -and $i.LinkType) { return $null }
    return $i
}

# The test picture (input-target) stands still while input-target.still is in its run folder:
# made new (CreateNew: never through a name that is already there), only in a run folder that is
# no link and only while the picture runs (its .keep file), and removed as a file. 1: the hold is
# in place (made now, or already there); 0: no picture to hold.
function Set-PictureStill {
    $trun = Get-PictureRun
    if (-not $trun) { return 0 }
    $sf = Join-Path $trun 'input-target.still'
    if (Get-RunFile $sf) { return 1 }
    try { ([IO.File]::Open($sf, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)).Dispose(); return 1 } catch { return 0 }
}

# The test picture's run folder while it runs (a folder, no link, with its .keep file), or $null.
function Get-PictureRun {
    $trun = Join-Path $RunsDir 'target'
    $ti = Get-Item -LiteralPath $trun -Force -ErrorAction SilentlyContinue
    if ($ti -and $ti.PSIsContainer -and -not (Test-Link $ti) -and (Get-RunFile (Join-Path $trun 'input-target.keep'))) { return $trun }
    return $null
}

# `lock` while the test picture runs: the picture makes the lock call itself. 4.7R on #102
# b8d1f73 lost 10 to 19 key events per run that Windows took before the gate closed, while
# 4.7K (the same counting, no lock) lost none: the task `lock` used to start in the session
# runs powershell.exe, a console program, whose console window comes up before
# -WindowStyle Hidden hides it and can take the focus, and with it the viewer's keys, from the
# picture. The request: input-target.lock in the picture's run folder, made new; the answer:
# input-target.locked, renamed into place by the picture once written. Old ones are removed
# first, both after. $null: no picture running (`lock` uses the task then). Else the answer
# (h7a.lock called=<0|1> at=<time> via=picture), or called=0 with error= when the request could
# not be made, no answer came within 5 s, or the answer is not one.
function Request-PictureLock {
    $trun = Get-PictureRun
    if (-not $trun) { return $null }
    $req = Join-Path $trun 'input-target.lock'
    $ans = Join-Path $trun 'input-target.locked'
    foreach ($p in $req, $ans, "$ans.tmp") { $g = Get-RunFile $p; if ($g) { [IO.File]::Delete($g.FullName) } }
    try { ([IO.File]::Open($req, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)).Dispose() }
    catch { return 'h7a.lock called=0 via=picture error=no_request' }
    $deadline = (Get-Date).AddSeconds(5)
    while ((Get-Date) -lt $deadline -and -not (Get-RunFile $ans)) { Start-Sleep -Milliseconds 20 }
    $g = Get-RunFile $ans
    $text = if (-not $g) { 'h7a.lock called=0 via=picture error=no_answer' } else {
        $a = (Read-Text $g.FullName).Trim()
        if ($a -match '^h7a\.lock called=[01] at=\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3} via=picture$') { $a } else { 'h7a.lock called=0 via=picture error=bad_answer' }
    }
    foreach ($p in $req, $ans) { $g = Get-RunFile $p; if ($g) { [IO.File]::Delete($g.FullName) } }
    return $text
}

function Clear-PictureStill {
    $g = Get-RunFile (Join-Path (Join-Path $RunsDir 'target') 'input-target.still')
    if ($g) { [IO.File]::Delete($g.FullName); return 1 }
    return 0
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

# Remove one run: stop and delete its task, delete its folder. -Save first copies its
# .txt and .log files to out\<run>-<time>-<file> (new files there, owned by Administrators).
function Remove-Run([string]$Name, [switch]$Save) {
    $run = Join-Path $RunsDir $Name
    try { Remove-Task "H7aConsole-$Name" } catch { Write-Warning "task H7aConsole-$Name`: $($_.Exception.Message)" }
    if (Test-Path -LiteralPath $run) {
        if ($Save -and (Test-Path -LiteralPath $OutDir)) {
            $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
            foreach ($f in @(Get-ChildItem -LiteralPath $run -Force -File -ErrorAction SilentlyContinue)) {
                if (@('.txt', '.log') -notcontains $f.Extension) { continue }
                $g = Get-RunFile $f.FullName
                if ($g) { [IO.File]::WriteAllBytes((Join-Path $OutDir "$Name-$stamp-$($f.Name)"), [IO.File]::ReadAllBytes($g.FullName)) }
            }
        }
        try { Remove-Tree $run }
        catch {
            Write-Warning "could not delete $run`: $($_.Exception.Message); its access list is set to SYSTEM and Administrators only"
            try { Set-DirAcl $run } catch { }
        }
    }
    Remove-Item -LiteralPath "$run.owner" -Force -ErrorAction SilentlyContinue
}

# Runs of another console user go at once; finished runs go when they are older than 2 minutes
# (a run that was just made may not have started yet).
function Clear-StaleRuns([string]$Sid) {
    if (-not (Test-Path -LiteralPath $RunsDir)) { return }
    foreach ($i in @(Get-ChildItem -LiteralPath $RunsDir -Force)) {
        # Removing a run also removes its .owner file, which may come later in this list.
        if (-not (Test-Path -LiteralPath $i.FullName)) { continue }
        $old = ((Get-Date) - $i.CreationTime).TotalSeconds -gt 120
        if ($i.Name -like '*.owner') {
            if ($old -and -not (Test-Path -LiteralPath ($i.FullName -replace '\.owner$', ''))) { Remove-Item -LiteralPath $i.FullName -Force }
            continue
        }
        $ownerFile = "$($i.FullName).owner"
        $owner = if (Test-Path -LiteralPath $ownerFile) { (Read-Text $ownerFile).Trim() } else { '' }
        $t = Get-ScheduledTask -TaskName "H7aConsole-$($i.Name)" -ErrorAction SilentlyContinue
        $running = $t -and $t.State -eq 'Running'
        if (($owner -and $owner -ne $Sid) -or ($old -and (-not $running -or -not $owner))) { Remove-Run $i.Name -Save }
    }
}

# The helper's own folder: made with its access list in one step, or one that passes
# Get-ManagedDirProblem (made by this helper and nobody else may change it) before anything in
# it is read or removed.
function Initialize-RootDir {
    if (New-ProtectedDir $Root) { return $true }
    $bad = Get-ManagedDirProblem $Root
    if ($bad) { throw "$bad; delete $Root, then run prepare again" }
    return $false
}

# make-file's folder, for the console user to read only. It is not in $Root: the host reads a
# file to send with the console user's unelevated rights, which cannot open $Root (SYSTEM and
# Administrators only), and every folder from the drive down must open for them. Every user
# may make folders in %ProgramData%, so the folder is made with its access list in one step
# (New-ProtectedDir). One that is there already is reused only when it passes
# Get-ManagedDirProblem (no link, owner SYSTEM or Administrators, protected access list, nobody
# else may change it), checked before anything in it is read or removed; otherwise the helper
# stops until it is deleted. Inside, links and other folders are removed (never followed), and
# files someone else could change; then the access list is written again for this console user.
function Initialize-FilesDir([string]$UserSid) {
    if (-not (New-ProtectedDir $FilesDir $UserSid 'ReadAndExecute')) {
        $bad = Get-ManagedDirProblem $FilesDir
        if ($bad) { throw "$bad; delete it, then run prepare again" }
        Clear-ManagedDir $FilesDir -KeepFiles
        Set-DirAcl $FilesDir $UserSid 'ReadAndExecute'
    }
    $bad = Get-ManagedDirProblem $FilesDir
    if ($bad) { throw "$bad; delete it, then run prepare again" }
}

# The helper's folders for the current console user. Links and folders that do not belong
# are removed first (never followed); then every access list is written again from scratch.
function Initialize-Root {
    $c = Get-ConsoleUser
    $sid = Get-Sid $c.User
    [void](Initialize-RootDir)
    foreach ($d in $OutDir, $SecretDir, $RunsDir) {
        $i = Get-Item -LiteralPath $d -Force -ErrorAction SilentlyContinue
        if ($i -and ((Test-Link $i) -or -not $i.PSIsContainer)) { Remove-Tree $d }
    }
    # Left by earlier versions of this helper ("files": make-file's folder was here).
    foreach ($n in 'viewer', 'disconnected-session.txt', 'uac-result.txt', 'files') { Remove-Tree (Join-Path $Root $n) }
    foreach ($d in $OutDir, $SecretDir) {
        if (-not (Test-Path -LiteralPath $d)) { continue }
        foreach ($i in @(Get-ChildItem -LiteralPath $d -Force)) {
            if ($i.PSIsContainer -or (Test-Link $i)) { Remove-Tree $i.FullName }
        }
    }
    Set-DirAcl $Root
    foreach ($d in $OutDir, $SecretDir, $RunsDir) {
        if (-not (Test-Path -LiteralPath $d)) { New-Item -ItemType Directory -Path $d | Out-Null }
        Set-DirAcl $d
    }
    # Files an earlier console user owned or had its own entry on: owner Administrators, only
    # the folder's entries.
    foreach ($d in $OutDir, $SecretDir) {
        foreach ($i in @(Get-ChildItem -LiteralPath $d -Force -File)) {
            $acl = Get-Acl -LiteralPath $i.FullName
            $explicit = @($acl.GetAccessRules($true, $false, [Security.Principal.SecurityIdentifier])).Count
            if ($explicit -or ($AdminSids -notcontains $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value)) {
                Invoke-Icacls @($i.FullName, '/setowner', "*$SidAdmins", '/Q')
                Invoke-Icacls @($i.FullName, '/reset', '/Q')
            }
        }
    }
    # make-file's folder, made here too so that prepare lists the same five folders every time.
    Initialize-FilesDir $sid
    Clear-StaleRuns $sid
    return [pscustomobject]@{ User = $c.User; Sid = $sid; Session = $c.Id }
}

# Run this script's in-session half in the console session as the console user, in a new run
# folder runs\<Name> and a task H7aConsole-<Name>. Normal level (default): the user may change
# that folder. -Highest: the folder stays SYSTEM and Administrators only (an elevated token
# writes there, the user's unelevated programs cannot). -Secret copies the stored password into
# it, -Marker makes empty files there before the user may change it, -File names the output
# file, copied to out when the run has written it. -Wait:$false leaves it running; -Keep keeps a
# run that answered (the viewer: it ends with the task). Otherwise the task and the folder are
# removed when the call returns, also after an error or a timeout.
function Invoke-InSession {
    param([string]$Inner, [hashtable]$Data = @{}, [switch]$Highest, [int]$Timeout = 60,
          [bool]$Wait = $true, [string]$Name, [int]$Minutes = 0, [switch]$Keep, [string]$File,
          [switch]$Secret, [string[]]$Marker = @())
    $u = Initialize-Root
    if (-not $Name) { $Name = [guid]::NewGuid().ToString('N').Substring(0, 8) }
    $task = "H7aConsole-$Name"
    $run = Join-Path $RunsDir $Name
    Remove-Run $Name
    $level = if ($Highest) { 'Highest' } else { 'Limited' }
    $kept = $false
    try {
        [IO.File]::WriteAllText("$run.owner", $u.Sid)
        New-Item -ItemType Directory -Path $run | Out-Null
        Set-DirAcl $run
        if ($Secret) {
            if (-not (Test-Path -LiteralPath $SecretFile)) { throw 'no stored test password: run password-store first' }
            Copy-Item -LiteralPath $SecretFile -Destination (Join-Path $run 'secret.bin')
            $Data['secret'] = Join-Path $run 'secret.bin'
        }
        foreach ($m in $Marker) { [IO.File]::WriteAllText((Join-Path $run $m), '') }
        if (-not $Highest) { Set-DirAcl $run $u.Sid 'Modify' }
        if ($File) { $Data['file'] = Join-Path $run $File }
        $Data['inner'] = $Inner
        $Data['run'] = $run
        $Data['result'] = Join-Path $run 'result.txt'
        $json = ConvertTo-Json -InputObject $Data -Compress
        $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($json))
        $arg = "-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$Self`" in-session -Blob $b64"
        if ($Minutes -le 0) { $Minutes = [math]::Ceiling($Timeout / 60) + 1 }
        $a = New-ScheduledTaskAction -Execute $Ps -Argument $arg -WorkingDirectory $run
        $p = New-ScheduledTaskPrincipal -UserId $u.User -LogonType Interactive -RunLevel $level
        $s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
            -ExecutionTimeLimit (New-TimeSpan -Minutes $Minutes) -MultipleInstances IgnoreNew
        Register-ScheduledTask -TaskName $task -Action $a -Principal $p -Settings $s -Force | Out-Null
        Start-ScheduledTask -TaskName $task
        if (-not $Wait) {
            $kept = $true
            return [pscustomobject]@{ Task = $task; Run = $run; Result = $Data['result']; User = $u.User; Sid = $u.Sid }
        }
        $started = Get-Date
        $deadline = $started.AddSeconds($Timeout)
        while ((Get-Date) -lt $deadline -and -not (Get-RunFile $Data['result'])) {
            Start-Sleep -Milliseconds 300
            $t = Get-ScheduledTask -TaskName $task -ErrorAction SilentlyContinue
            # Ended without a result (give the scheduler a few seconds to start it first).
            if ((-not $t -or $t.State -ne 'Running') -and ((Get-Date) - $started).TotalSeconds -gt 5) {
                Start-Sleep -Milliseconds 500; break
            }
        }
        $r = Get-RunFile $Data['result']
        $text = if ($r) { Read-Text $r.FullName } else {
            $info = Get-ScheduledTaskInfo -TaskName $task -ErrorAction SilentlyContinue
            "h7a.$Inner error=no_result task_result=$(if ($info) { '0x{0:x}' -f $info.LastTaskResult } else { 'none' }) user=$($u.User) level=$level"
        }
        if ($File) {
            $f = Get-RunFile $Data['file']
            if ($f) { [IO.File]::WriteAllBytes((Join-Path $OutDir $File), [IO.File]::ReadAllBytes($f.FullName)) }
        }
        if ($Keep -and $r) { $kept = $true }
        else {
            # Let it exit on its own first: stopping a task also ends what it started.
            [void](Wait-TaskStopped $task 10)
        }
        return $text.TrimEnd()
    } finally {
        if (-not $kept) { Remove-Run $Name }
    }
}

# --- automatic sign-in (autologon): the password is kept as the LSA secret DefaultPassword ---
function Initialize-Lsa {
    if ('H7aLsa' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class H7aLsa {
    [StructLayout(LayoutKind.Sequential)] struct UNI { public ushort Length; public ushort MaximumLength; public IntPtr Buffer; }
    [StructLayout(LayoutKind.Sequential)] struct OA { public int Length; public IntPtr RootDirectory; public IntPtr ObjectName; public uint Attributes; public IntPtr SecurityDescriptor; public IntPtr SecurityQualityOfService; }
    [DllImport("advapi32.dll")] static extern uint LsaOpenPolicy(IntPtr system, ref OA oa, uint access, out IntPtr h);
    [DllImport("advapi32.dll")] static extern uint LsaStorePrivateData(IntPtr h, ref UNI key, IntPtr data);
    [DllImport("advapi32.dll")] static extern uint LsaRetrievePrivateData(IntPtr h, ref UNI key, out IntPtr data);
    [DllImport("advapi32.dll")] static extern uint LsaFreeMemory(IntPtr p);
    [DllImport("advapi32.dll")] static extern uint LsaClose(IntPtr h);
    [DllImport("advapi32.dll")] static extern int LsaNtStatusToWinError(uint s);
    static UNI Make(string s) { var u = new UNI(); u.Buffer = Marshal.StringToHGlobalUni(s); u.Length = (ushort)(s.Length * 2); u.MaximumLength = (ushort)(s.Length * 2 + 2); return u; }
    static void Zero(IntPtr p, int n) { for (int i = 0; i < n; i++) Marshal.WriteByte(p, i, 0); }
    static uint Open(uint access, out IntPtr h) { var oa = new OA(); oa.Length = Marshal.SizeOf(typeof(OA)); return LsaOpenPolicy(IntPtr.Zero, ref oa, access, out h); }
    // 0 or a Windows error code. Delete(name) is separate: PowerShell passes $null to a string
    // parameter as "", which would store an empty secret instead of deleting it.
    public static int Store(string name, string value) { return string.IsNullOrEmpty(value) ? 87 : Put(name, value); }
    // The same from a BSTR (Marshal.SecureStringToBSTR) of n characters, so the password is never a
    // .NET string; the caller zeroes and frees it (Marshal.ZeroFreeBSTR).
    public static int StoreBstr(string name, IntPtr bstr, int n) {
        if (bstr == IntPtr.Zero || n <= 0 || n > 32000) return 87;
        IntPtr h; uint st = Open(0x20 /* POLICY_CREATE_SECRET */, out h);
        if (st != 0) return LsaNtStatusToWinError(st);
        var k = Make(name); var v = new UNI(); v.Buffer = bstr; v.Length = (ushort)(n * 2); v.MaximumLength = (ushort)(n * 2);
        IntPtr pv = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(UNI)));
        try {
            Marshal.StructureToPtr(v, pv, false);
            st = LsaStorePrivateData(h, ref k, pv);
            return st == 0 ? 0 : LsaNtStatusToWinError(st);
        } finally { Marshal.FreeHGlobal(pv); Marshal.FreeHGlobal(k.Buffer); LsaClose(h); }
    }
    // 0, or a Windows error code (2: there was none).
    public static int Delete(string name) { return Put(name, null); }
    // A test sign-in (interactive, like the automatic one) with the password in a BSTR: 0 when it
    // is accepted, else the Windows error (1326: wrong user name or password). No profile is loaded.
    [DllImport("advapi32.dll", EntryPoint = "LogonUserW", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool LogonUser(string user, string domain, IntPtr password, int type, int provider, out IntPtr token);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    public static int CheckLogon(string user, string domain, IntPtr bstr) {
        IntPtr t;
        if (!LogonUser(user, domain, bstr, 2 /* LOGON32_LOGON_INTERACTIVE */, 0, out t)) return Marshal.GetLastWin32Error();
        CloseHandle(t);
        return 0;
    }
    static int Put(string name, string value) {
        IntPtr h; uint st = Open(0x20 /* POLICY_CREATE_SECRET */, out h);
        if (st != 0) return LsaNtStatusToWinError(st);
        var k = Make(name); IntPtr pv = IntPtr.Zero; var v = new UNI();
        try {
            if (value != null) { v = Make(value); pv = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(UNI))); Marshal.StructureToPtr(v, pv, false); }
            st = LsaStorePrivateData(h, ref k, pv);  // pv NULL: delete the secret
            return st == 0 ? 0 : LsaNtStatusToWinError(st);
        } finally {
            Marshal.FreeHGlobal(k.Buffer);
            if (v.Buffer != IntPtr.Zero) { Zero(v.Buffer, v.MaximumLength); Marshal.FreeHGlobal(v.Buffer); }
            if (pv != IntPtr.Zero) Marshal.FreeHGlobal(pv);
            LsaClose(h);
        }
    }
    // 1 present, 2 present but empty, 0 absent, -n a Windows error. The value is wiped at once,
    // never returned.
    public static int Exists(string name) {
        IntPtr h; uint st = Open(0x4 /* POLICY_GET_PRIVATE_INFORMATION */, out h);
        if (st != 0) return -LsaNtStatusToWinError(st);
        var k = Make(name); IntPtr data = IntPtr.Zero;
        try {
            st = LsaRetrievePrivateData(h, ref k, out data);
            if (st == 0xC0000034) return 0;  // STATUS_OBJECT_NAME_NOT_FOUND
            if (st != 0) return -LsaNtStatusToWinError(st);
            int len = 0;
            if (data != IntPtr.Zero) {
                var u = (UNI)Marshal.PtrToStructure(data, typeof(UNI));
                len = u.Length;
                if (u.Buffer != IntPtr.Zero) Zero(u.Buffer, u.Length);
            }
            return len > 0 ? 1 : 2;
        } finally {
            if (data != IntPtr.Zero) LsaFreeMemory(data);
            Marshal.FreeHGlobal(k.Buffer);
            LsaClose(h);
        }
    }
}
'@
}

function Get-BootStamp { (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.ToString('yyyyMMddHHmmss') }

function Get-BootTime { (Get-CimInstance Win32_OperatingSystem).LastBootUpTime.ToString('yyyy-MM-dd HH:mm:ss') }

# What this helper armed (the marker's text), or $null.
function Get-AutologonMarker {
    $k = Get-ItemProperty -Path $MarkerKey -ErrorAction SilentlyContinue
    if ($k -and ($k.PSObject.Properties.Name -contains $MarkerName)) { return [string]$k.$MarkerName }
    return $null
}

function Get-AutologonFacts {
    Initialize-Lsa
    $k = Get-ItemProperty -Path $Winlogon
    $names = @($k.PSObject.Properties.Name)
    $v = @{}
    foreach ($n in 'AutoAdminLogon', 'DefaultUserName', 'DefaultDomainName', 'AutoLogonCount') {
        $v[$n] = if ($names -contains $n) { [string]$k.$n } else { 'absent' }
    }
    $lsa = [H7aLsa]::Exists('DefaultPassword')
    @{
        auto_admin_logon = $v['AutoAdminLogon']
        default_user     = "$($v['DefaultDomainName'])\$($v['DefaultUserName'])"
        autologon_count  = $v['AutoLogonCount']
        default_password = if ($names -contains 'DefaultPassword') { 'present' } else { 'absent' }
        lsa_secret       = if ($lsa -eq 1) { 'present' } elseif ($lsa -eq 2) { 'empty' } elseif ($lsa -eq 0) { 'absent' } else { "error$(-$lsa)" }
        off_task         = [int][bool](Get-ScheduledTask -TaskName $AutoOffTask -ErrorAction SilentlyContinue)
        marker           = [int][bool](Get-AutologonMarker)
    }
}

function Get-AutologonState {
    $f = Get-AutologonFacts
    "auto_admin_logon=$($f.auto_admin_logon) default_user=$($f.default_user) autologon_count=$($f.autologon_count) default_password=$($f.default_password) lsa_secret=$($f.lsa_secret) off_task=$($f.off_task) marker=$($f.marker)"
}

# Cleared: no stored password (LSA secret or registry value), AutoAdminLogon not 1, no AutoLogonCount,
# task and marker gone.
function Test-AutologonCleared($f) {
    $f.lsa_secret -eq 'absent' -and $f.default_password -eq 'absent' -and $f.auto_admin_logon -ne '1' -and
        $f.autologon_count -eq 'absent' -and -not $f.off_task -and -not $f.marker
}

# Something of an automatic sign-in is on this PC: AutoAdminLogon=1, a stored password (LSA secret or
# registry value, or one that cannot be read), or an AutoLogonCount. Without this helper's marker or
# task it is not this helper's: autologon refuses to arm over it, and autologon-off and cleanup leave
# it as it is, so a count that was there before the test is never overwritten or removed.
function Test-AutologonSetUp($f) {
    $f.auto_admin_logon -eq '1' -or $f.lsa_secret -ne 'absent' -or $f.default_password -ne 'absent' -or $f.autologon_count -ne 'absent'
}

# Delete the stored password (LSA secret and registry value), AutoAdminLogon=0, no count. Called only
# for what this helper armed (its marker or task is there, or arming is being rolled back), and it
# arms only when no AutoLogonCount is there, so the count removed here is the one it wrote.
function Clear-Autologon {
    Initialize-Lsa
    $rc = [H7aLsa]::Delete('DefaultPassword')
    Set-ItemProperty -Path $Winlogon -Name AutoAdminLogon -Value '0' -Type String
    foreach ($n in 'DefaultPassword', 'AutoLogonCount') { Remove-ItemProperty -Path $Winlogon -Name $n -ErrorAction SilentlyContinue }
    if ($rc -eq 0) { 'deleted' } elseif ($rc -eq 2) { 'was_absent' } else { "error$rc" }
}

# Write a result line to a record file; $false when it could not. Never throws: a record is evidence
# only, and a failed write must not stop the clear or keep the task (which would run every minute).
# It writes only into the file New-AutologonRecord created under the lock: one that is gone by then
# (another run made room, say) is not made again, so no file is ever added outside the lock.
function Write-AutologonRecord([string]$Record, [string]$Line) {
    if (-not $Record) { return $true }
    if ($script:AutoOffRecordFull) { return $false }
    try {
        $b = (New-Object Text.UTF8Encoding($false)).GetBytes($Line)
        $s = [IO.File]::Open($Record, 'Truncate', 'Write')
        try { $s.Write($b, 0, $b.Length) } finally { $s.Dispose() }
        return $true
    } catch { return $false }
}

# Why a result line has no record file: no room (the oldest could not be removed) or a failed write.
function Get-AutologonRecordError { if ($script:AutoOffRecordFull) { 'record_rotation_failed' } else { 'record_not_written' } }

# Call it as @(Get-AutologonRecordFiles): a function's output is unrolled, so with 0 or 1 files it is
# not an array, and .Count on that fails under Set-StrictMode.
function Get-AutologonRecordFiles {
    @(Get-ChildItem -LiteralPath $OutDir -Filter 'autologon-off-*.txt' -File -Force -ErrorAction Stop |
        Where-Object { $_.Name -match '^autologon-off-\d{8}-\d{6}\.txt$' } | Sort-Object Name)
}

# The lock for the result files. SYSTEM (the task's run) and Administrators (a run by hand) can both
# open it, whichever of them made it.
function New-AutologonRecordLock {
    $sec = New-Object Security.AccessControl.MutexSecurity
    foreach ($t in [Security.Principal.WellKnownSidType]::LocalSystemSid, [Security.Principal.WellKnownSidType]::BuiltinAdministratorsSid) {
        $sec.AddAccessRule((New-Object Security.AccessControl.MutexAccessRule(
            [Security.Principal.SecurityIdentifier]::new($t, $null), [Security.AccessControl.MutexRights]::FullControl, [Security.AccessControl.AccessControlType]::Allow)))
    }
    $made = $false
    # Windows PowerShell 5.1 takes the access list in the constructor, PowerShell 7 through MutexAcl.
    if ('Threading.MutexAcl' -as [type]) { return [Threading.MutexAcl]::Create($false, $AutoOffRecordLock, [ref]$made, $sec) }
    [Threading.Mutex]::new($false, $AutoOffRecordLock, [ref]$made, $sec)
}

# The record file for this autologon-off run (out\autologon-off-<time>.txt), or $null without out\.
# The oldest records go first so at most $AutoOffRecordsKept stay with this one: a clear that keeps
# failing is tried every minute and each try writes one. The folder is read again after that, and
# only when fewer than $AutoOffRecordsKept are left is this run's file created, still under the
# lock, so a run at the same time counts it; otherwise (the oldest could not be removed, the folder
# cannot be read, or the lock was not free within $AutoOffRecordLockSeconds) $script:AutoOffRecordFull
# is set and no record is written, so the count never grows past the cap. The clear itself does not
# depend on it.
function New-AutologonRecord {
    if (-not (Test-Path -LiteralPath $OutDir)) { return $null }
    $script:AutoOffRecordFull = $true
    $next = { Join-Path $OutDir ('autologon-off-{0}.txt' -f (Get-Date -Format 'yyyyMMdd-HHmmss')) }
    $path = $null; $lock = $null; $held = $false
    try {
        $lock = New-AutologonRecordLock
        # A run that ended while holding it leaves it abandoned: the wait still gets it.
        try { $held = $lock.WaitOne($AutoOffRecordLockSeconds * 1000) }
        catch { $e = $_.Exception; while ($e -and -not $held) { $held = $e -is [Threading.AbandonedMutexException]; $e = $e.InnerException } }
        if ($held) {
            $old = @(Get-AutologonRecordFiles)
            if ($old.Count -ge $AutoOffRecordsKept) {
                foreach ($o in ($old | Select-Object -First ($old.Count - $AutoOffRecordsKept + 1))) {
                    try { Remove-Item -LiteralPath $o.FullName -Force -ErrorAction Stop } catch { }
                }
            }
            $script:AutoOffRecordFull = (@(Get-AutologonRecordFiles).Count -ge $AutoOffRecordsKept)
            if (-not $script:AutoOffRecordFull) {
                # A name another run took this second: the next second's. A file that cannot be
                # created now cannot be written later either (error=record_not_written).
                $path = & $next
                while (Test-Path -LiteralPath $path) { Start-Sleep -Milliseconds 250; $path = & $next }
                try { [IO.File]::Open($path, 'CreateNew', 'Write').Dispose() } catch { }
            }
        }
    } catch { $script:AutoOffRecordFull = $true } finally {
        if ($held) { try { $lock.ReleaseMutex() } catch { } }
        if ($lock) { $lock.Dispose() }
    }
    if (-not $path) { $path = & $next }
    return $path
}

# Clear the automatic sign-in this helper armed and read it back. Only when it reads back cleared
# are the marker and then the task removed (the task last: it may be the one running this, and
# while it and the marker stay, the next start or cleanup tries again). -Record: a file that gets
# the result line before the task is removed, and again after; when it cannot be written, the line
# gets error=record_not_written (error=record_rotation_failed when there was no room for it) and the
# task is removed all the same. Returns the result line.
function Undo-Autologon([string]$Prefix, [string]$Record) {
    $lsa = 'error'
    try { $lsa = Clear-Autologon } catch { $lsa = "error'$($_.Exception.Message)'" }
    $f = Get-AutologonFacts
    $state = "auto_admin_logon=$($f.auto_admin_logon) default_user=$($f.default_user) autologon_count=$($f.autologon_count) default_password=$($f.default_password) lsa_secret=$($f.lsa_secret)"
    if ($f.lsa_secret -ne 'absent' -or $f.default_password -ne 'absent' -or $f.auto_admin_logon -ne '0' -or $f.autologon_count -ne 'absent') {
        $line = "$Prefix error=not_cleared lsa_clear=$lsa $state off_task=$($f.off_task) marker=$($f.marker) (task and marker kept: run autologon-off again)"
        if (-not (Write-AutologonRecord $Record $line)) { $line += " error=$(Get-AutologonRecordError)" }
        return $line
    }
    Remove-Item -Path $MarkerKey -Recurse -Force -ErrorAction SilentlyContinue
    $mk = [int][bool](Get-AutologonMarker)
    $line = "$Prefix cleared=1 lsa_clear=$lsa $state marker=$mk"
    if ($mk) { $line += ' error=marker_not_removed (task kept)' }
    $written = $false
    try {
        $written = Write-AutologonRecord $Record $line
    } finally {
        # Whether or not the record was written (or this run is being stopped): with the stored
        # password and the marker gone, the task has nothing left to clear.
        if (-not $mk -and (Get-ScheduledTask -TaskName $AutoOffTask -ErrorAction SilentlyContinue)) {
            try { Unregister-ScheduledTask -TaskName $AutoOffTask -Confirm:$false } catch { $line += ' error=task_not_removed' }
        }
    }
    $line += " off_task=$([int][bool](Get-ScheduledTask -TaskName $AutoOffTask -ErrorAction SilentlyContinue))"
    if (-not $written) { $line += " error=$(Get-AutologonRecordError)" }
    elseif (-not (Write-AutologonRecord $Record $line)) { $line += ' error=record_not_updated' }
    return $line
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

# The stored test password, from the copy in this run's folder.
function Get-StoredPassword($d) {
    Add-Type -AssemblyName System.Security
    $f = if ($d.PSObject.Properties['secret']) { [string]$d.secret } else { '' }
    if (-not $f -or -not [IO.File]::Exists($f)) { throw 'no stored test password: run password-store first' }
    $plain = [Security.Cryptography.ProtectedData]::Unprotect([IO.File]::ReadAllBytes($f), $null, 'LocalMachine')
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
    [DllImport("user32.dll")] public static extern bool HideCaret(IntPtr h);
    [DllImport("user32.dll")] public static extern bool ShowCaret(IntPtr h);
    [DllImport("user32.dll")] public static extern uint SendInput(uint n, INPUT[] inputs, int size);
    [DllImport("user32.dll")] public static extern uint MapVirtualKeyW(uint code, uint type);
    [DllImport("user32.dll")] public static extern bool LockWorkStation();
    [DllImport("user32.dll", SetLastError = true)] public static extern bool ExitWindowsEx(uint flags, uint reason);
    [DllImport("user32.dll")] static extern int GetMessageTime();
    // The test picture's log line for the key it is handling now: the local time (as Get-Date
    // gives it), the text, then ago=<ms>: how long before that time the key message was made. The
    // key message carries Windows' time stamp of it (GetMessageTime: the tick count when the
    // message was placed in the picture's queue; SendInput with time 0 lets Windows stamp it);
    // ago is the tick count now less that stamp. Both read the tick count, which moves in steps
    // of up to 16 ms. The three are read one right after the other, so the line's time is when
    // the picture handled the key and the line minus ago is when its message was made, on the
    // clock host.log uses too. Review of #104 r14 (item 1): that is not when the agent's SendInput
    // was taken. The message is made at or after the moment the agent called SendInput, and how
    // much later is in no log, so this time can show a key was sent before a line on host.log
    // (made well before it), never that it was sent after one.
    public static string KeyLine(string what) {
        int tick = Environment.TickCount; int stamp = GetMessageTime(); DateTime now = DateTime.Now;
        var inv = System.Globalization.CultureInfo.InvariantCulture;
        return now.ToString("HH:mm:ss.fff", inv) + " " + what + " ago=" + unchecked((uint)(tick - stamp)).ToString(inv);
    }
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
            # The working folder is this run's own folder (the task's).
            if ($d.viewerDir) {
                $psi.EnvironmentVariables['LOCALAPPDATA'] = Join-Path $d.viewerDir 'local'
                $psi.EnvironmentVariables['TEMP'] = Join-Path $d.viewerDir 'temp'
                $psi.EnvironmentVariables['TMP'] = Join-Path $d.viewerDir 'temp'
            }
            $p = [Diagnostics.Process]::Start($psi)
            if ($p.WaitForExit([int]$d.timeoutMs)) { Say "h7a.run exit=$($p.ExitCode)" }
            else {
                # Too long: end it and what it started, so nothing keeps the run folder.
                & taskkill.exe /T /F /PID $p.Id 2>&1 | Out-Null
                Say "h7a.run error=timeout pid=$($p.Id) stopped=$([int]$p.WaitForExit(5000))"
            }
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
            $pw = Get-StoredPassword $d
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
            # Runs until the time is up or input-target-stop deletes the .keep file.
            $log = Join-Path $d.run 'input-target.log'
            $keep = Join-Path $d.run 'input-target.keep'
            function TL([string]$s) { [IO.File]::AppendAllText($log, ("{0} {1}`r`n" -f (Get-Date -Format 'HH:mm:ss.fff'), $s)) }
            $scr = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
            $f = New-Object System.Windows.Forms.Form
            $f.Text = 'JerisLink H7a test picture'
            $f.FormBorderStyle = 'None'; $f.StartPosition = 'Manual'; $f.TopMost = $true; $f.ShowInTaskbar = $false
            $f.Bounds = $scr
            # A fixed 8x6 pattern of strong colours: easy to tell from any Windows screen.
            $colors = @('#d32f2f', '#1976d2', '#388e3c', '#fbc02d', '#7b1fa2', '#00838f', '#f57c00', '#5d4037')
            # -Moving (Step 4.7): a white block, 1/8 of the width and 8 px high, runs along the top
            # edge (2 px a millisecond), redrawn about every 15 ms, so the desktop changes all the
            # time and capture (DDA: a frame only when the picture changes) hands out frames up to
            # the lock. It covers at most 8 px of the top row of the 8x6 grid.
            $moving = [bool]($d.PSObject.Properties['moving'] -and $d.moving)
            # While `lock` (run elevated) keeps input-target.still in this run's folder, the block
            # stands still where it is (target.still=1 in the log, target.still=0 when it moves
            # again), the text box's blinking caret is hidden (a blink is a change, and a frame,
            # too) and a key does not change the text (its key down and key up are still logged):
            # around the lock call the desktop itself does not change.
            $stillFile = Join-Path $d.run 'input-target.still'
            $st = @{ still = $false; bx = -10000 }
            $f.Add_Paint({ param($s, $e)
                $cw = $f.ClientSize.Width / 8; $ch = $f.ClientSize.Height / 6
                for ($y = 0; $y -lt 6; $y++) { for ($x = 0; $x -lt 8; $x++) {
                    $c = [System.Drawing.ColorTranslator]::FromHtml($colors[($x + 3 * $y) % 8])
                    $br = New-Object System.Drawing.SolidBrush $c
                    $e.Graphics.FillRectangle($br, [float]($x * $cw), [float]($y * $ch), [float]$cw + 1, [float]$ch + 1); $br.Dispose()
                } }
                if ($moving) {
                    $bw = [int]($f.ClientSize.Width / 8)
                    if (-not $st.still) { $st.bx = [int](($sw.ElapsedMilliseconds * 2) % ($f.ClientSize.Width + $bw)) - $bw }
                    $e.Graphics.FillRectangle([System.Drawing.Brushes]::White, $st.bx, 0, $bw, 8)
                }
            })
            $tb = New-Object System.Windows.Forms.TextBox
            $tb.Font = New-Object System.Drawing.Font('Consolas', 28)
            $tb.Width = [int]($scr.Width / 2); $tb.Left = [int](($scr.Width - $tb.Width) / 2)
            $tb.Top = [int]($scr.Height / 2 - 30)
            $f.Controls.Add($tb)
            $tb.Add_MouseDown({ param($s, $e) TL "target.click where=textbox button=$($e.Button) x=$($e.X) y=$($e.Y)" })
            $f.Add_MouseDown({ param($s, $e) TL "target.click where=picture button=$($e.Button) x=$($e.X) y=$($e.Y)" })
            # The text box's value in the log: its last 64 characters at most ('...' before them),
            # so a long typing run (Step 4.7R) does not make the log grow with its square.
            function TV { $v = [string]$tb.Text; if ($v.Length -gt 64) { '...' + $v.Substring($v.Length - 64) } else { $v } }
            $tb.Add_TextChanged({ TL "target.text value='$(TV)'" })
            $tb.Add_KeyDown({ param($s, $e) if ($e.KeyCode -eq 'Return') { TL "target.enter value='$(TV)'" } })
            # Every key that reaches the picture (the form sees it before the text box: KeyPreview):
            # target.key down|up vk=<n> ago=<ms>. Step 4.7R counts them against the input Windows took, and
            # key-count (Step 4.7K) checks on the machine that both sides match. Neither handler marks
            # the key handled or suppressed, so each key down should be followed by its key up in
            # the log (key-count checks that too). While the picture is held still only the key's character is dropped (the text
            # box's KeyPress, WM_CHAR): no new text, so no frame from it. Review of #104 r13 (item
            # 1): each key line ends with ago=<ms> (H7aUi.KeyLine): the line's time is when this
            # handler ran, which can be well after the key message was made while the picture
            # paints; the line's time less ago is when the message was made (at or after the
            # agent's SendInput: review of #104 r14, item 1), which lock-check puts against the
            # gate's closing.
            $f.KeyPreview = $true
            function TK([string]$s) { [IO.File]::AppendAllText($log, [H7aUi]::KeyLine($s) + "`r`n") }
            $f.Add_KeyDown({ param($s, $e) TK "target.key down vk=$([int]$e.KeyCode)" })
            $f.Add_KeyUp({ param($s, $e) TK "target.key up vk=$([int]$e.KeyCode)" })
            $tb.Add_KeyPress({ param($s, $e) if ($st.still) { $e.Handled = $true } })
            # A key Windows takes while another window has the focus goes to that window, not here:
            # target.focus=0 when the picture loses the focus to another window, target.focus=1 when
            # it has it again. lock-check and key-count read the 0 lines.
            $f.Add_Activated({ TL 'target.focus=1' })
            $f.Add_Deactivate({ TL 'target.focus=0' })
            # `lock` with this picture running (Request-PictureLock): the picture makes the lock
            # call itself when input-target.lock appears in its run folder. It removes the request
            # first (one call per request), logs target.lock called=<0|1> at=<time just before the
            # call> and answers in input-target.locked (an old one removed first), written under
            # another name and then renamed, so `lock` never reads half an answer.
            $lockReq = Join-Path $d.run 'input-target.lock'
            $lockAns = Join-Path $d.run 'input-target.locked'
            $lt = New-Object System.Windows.Forms.Timer; $lt.Interval = 15
            $lt.Add_Tick({
                if (-not [IO.File]::Exists($lockReq)) { return }
                try { [IO.File]::Delete($lockReq) } catch { return }
                $at = (Get-Date).ToString("yyyy-MM-dd'T'HH:mm:ss.fff", [Globalization.CultureInfo]::InvariantCulture)
                $ok = [int][H7aUi]::LockWorkStation()
                TL "target.lock called=$ok at=$at"
                try { [IO.File]::WriteAllText("$lockAns.tmp", "h7a.lock called=$ok at=$at via=picture"); [IO.File]::Delete($lockAns); [IO.File]::Move("$lockAns.tmp", $lockAns) }
                catch { TL "target.lock answer_failed='$($_.Exception.Message)'" }
            })
            $sw = [Diagnostics.Stopwatch]::StartNew()
            $t = New-Object System.Windows.Forms.Timer; $t.Interval = 500
            $t.Add_Tick({ if ($sw.Elapsed.TotalSeconds -ge $d.seconds -or -not [IO.File]::Exists($keep)) { $t.Stop(); $mt.Stop(); $lt.Stop(); $f.Close() } })
            $mt = New-Object System.Windows.Forms.Timer; $mt.Interval = 15
            $mt.Add_Tick({
                $now = [IO.File]::Exists($stillFile)
                if ($now -ne $st.still) {
                    $st.still = $now
                    # HideCaret hides it only when the text box has the caret (0: the box had none, so no
                    # caret of the picture blinks). ShowCaret undoes it (0: the box lost the caret since,
                    # and gets a new, shown one when it has the focus again).
                    $caret = if ($now) { [int][H7aUi]::HideCaret($tb.Handle) } else { [int][H7aUi]::ShowCaret($tb.Handle) }
                    TL "target.still=$([int]$now) caret=$caret"
                }
                if (-not $now) { $f.Invalidate((New-Object System.Drawing.Rectangle(0, 0, $f.ClientSize.Width, 8))) }
            })
            # front=1: the picture took the foreground, so input the viewer sends goes to it. A
            # window Windows keeps above it (a first sign-in's privacy settings page, say) gives 0.
            $f.Add_Shown({ $t.Start(); $lt.Start(); if ($moving) { $mt.Start() }; $f.Activate(); TL "target.ready screen=$($scr.Width)x$($scr.Height) session=$((Get-Process -Id $PID).SessionId) front=$([int][H7aUi]::Front($f.Handle)) moving=$([int]$moving)" })
            [System.Windows.Forms.Application]::Run($f)
            TL 'target.end'
            Say 'h7a.input-target ended'
        }
        'uac' {
            $marker = Join-Path $d.run 'uac-marker.txt'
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
            Say "h7a.uac requester_front=$([int]$front) result=$how marker=$([int][IO.File]::Exists($marker))"
        }
        'lock' {
            # at=: the time just before the call (local time, as the agent's log has it). The lock
            # cannot begin before it, so Step 4.7 checks every frame handed out after it.
            $calledAt = (Get-Date).ToString("yyyy-MM-dd'T'HH:mm:ss.fff", [Globalization.CultureInfo]::InvariantCulture)
            Say "h7a.lock called=$([int][H7aUi]::LockWorkStation()) at=$calledAt via=task"
        }
        'signout' {
            # EWX_LOGOFF (0) | EWX_FORCEIFHUNG (0x10): sign out this process's own user. It returns
            # at once; the sign-out goes on after this result is written.
            $sess = (Get-Process -Id $PID).SessionId
            $ok = [H7aUi]::ExitWindowsEx([uint32]0x10, [uint32]2147483648)  # reason: planned, other
            $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            Write-Result $d "h7a.signout called=$([int]$ok) err=$err session=$sess"
        }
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
            # The user's saved viewer address, once: the remote-shell half keeps it, viewer-stop
            # puts it back.
            if ($d.save) {
                $v = (Get-ItemProperty -Path 'HKCU:\Software\Jeris\Jerislink' -Name HostIp -ErrorAction SilentlyContinue)
                $line = if ($v) { 'present=1 value=' + $v.HostIp } else { 'present=0' }
                [IO.File]::WriteAllText((Join-Path $d.run 'saved-address.txt'), $line)
            }
            $local = Join-Path $d.run 'local'; $temp = Join-Path $d.run 'temp'
            foreach ($p in $local, $temp) { [void][IO.Directory]::CreateDirectory($p) }
            $psi = New-Object Diagnostics.ProcessStartInfo $d.exe, "--source-ip $($d.hostIp)"
            $psi.UseShellExecute = $false
            $psi.EnvironmentVariables['LOCALAPPDATA'] = $local
            $psi.EnvironmentVariables['TEMP'] = $temp
            $psi.EnvironmentVariables['TMP'] = $temp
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
            $pw = Get-StoredPassword $d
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
                $code = if ($ch -ge 'a' -and $ch -le 'z') { [int][char]::ToUpper($ch) } elseif ($ch -ge '0' -and $ch -le '9') { [int]$ch } elseif ($ch -eq '-') { 0xBD } else { 0 }
                if (-not $code) { continue }
                $n += [H7aUi]::Key([uint16]$code, $false); Start-Sleep -Milliseconds 40
                $n += [H7aUi]::Key([uint16]$code, $true); Start-Sleep -Milliseconds 60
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
        'viewer-stream' {
            # Step 4.7R: the viewer types all through a lock call. The viewer is brought to the front
            # once; after delayMs of quiet a letter (A to Z in turn) goes every 100 ms (down, 30 ms,
            # up, 70 ms) until the time is up, viewer-stream-stop deletes the .keep file, or the
            # viewer is no longer in front (it is never brought back: input would go elsewhere).
            $log = Join-Path $d.run 'viewer-stream.log'
            $keep = Join-Path $d.run 'viewer-stream.keep'
            function SLog([string]$s) { [IO.File]::AppendAllText($log, ("{0} {1}`r`n" -f (Get-Date -Format 'HH:mm:ss.fff'), $s)) }
            $w = Get-SessionWindow $d.exe
            $front = if ($w) { [H7aUi]::Front($w.Hwnd) } else { $false }
            SLog "stream.ready front=$([int]$front) delay_ms=$($d.delayMs) seconds=$($d.seconds)$(if (-not $w) { ' error=no_session_window' })"
            $i = 0; $n = 0; $why = 'not_front'
            if ($front) {
                $sw = [Diagnostics.Stopwatch]::StartNew()
                Start-Sleep -Milliseconds ([int]$d.delayMs)
                while ($true) {
                    if ($sw.Elapsed.TotalSeconds -ge $d.seconds) { $why = 'time'; break }
                    if (-not [IO.File]::Exists($keep)) { $why = 'stopped'; break }
                    if ([H7aUi]::GetForegroundWindow() -ne $w.Hwnd) { $why = 'not_front'; break }
                    $streamKey = 0x41 + ($i % 26)
                    $k = [H7aUi]::Key([uint16]$streamKey, $false); Start-Sleep -Milliseconds 30
                    $k += [H7aUi]::Key([uint16]$streamKey, $true); Start-Sleep -Milliseconds 70
                    $n += $k; $i++
                    SLog "stream.key vk=$streamKey sent=$k"
                }
            }
            SLog "stream.end keys=$i events_sent=$n reason=$why"
            Say "h7a.viewer-stream keys=$i events_sent=$n reason=$why"
        }
        'viewer-restore' {
            $key = 'HKCU:\Software\Jeris\Jerislink'
            if ($d.line -match '^present=1 value=([0-9A-Za-z.:\-]*)$') {
                if (-not (Test-Path $key)) { New-Item -Path $key -Force | Out-Null }
                Set-ItemProperty -Path $key -Name HostIp -Value $Matches[1] -Type String
                Say 'h7a.viewer-stop address=restored'
            } elseif ($d.line -eq 'present=0') {
                Remove-ItemProperty -Path $key -Name HostIp -ErrorAction SilentlyContinue
                Say 'h7a.viewer-stop address=removed (there was none before)'
            } else { Say 'h7a.viewer-stop error=bad_saved_address' }
        }
        default { Say "h7a.in-session error=unknown_inner inner=$($d.inner)" }
    }
}

# The result goes back to the remote shell through a file in the run's folder. An action that
# must keep running after it has answered (the viewer) writes it itself, early.
$script:ResultWritten = $false
function Write-Result($d, [string]$text) {
    if ($script:ResultWritten) { return }
    [IO.File]::WriteAllText("$($d.result).tmp", $text, [Text.Encoding]::UTF8)
    # .NET, not the cmdlets: the user may not read the folders above the run folder.
    if ([IO.File]::Exists($d.result)) { [IO.File]::Delete($d.result) }
    [IO.File]::Move("$($d.result).tmp", $d.result)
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

# The running agent (pid, session, start), the lines it wrote to host.log (agent.identity, its last
# desktop.gate line, the counters of its last stats line) and the last desktop.gate line of any agent.
# host.log lines carry no pid. An agent writes "agent.identity ... session=<its session> ..." right
# after its banner, so the agent's own lines start at the last agent.identity line of the log, and
# only when that line has the agent's session and is not older than the process (host.log times are
# local milliseconds, like the process start). Nothing before it counts, so a line of an earlier
# agent (such as its Winlogon line just before this agent started) is never taken for this one's;
# with no such line yet: error=no_identity and nothing is attributed. Exactly one agent must run.
# The gate starts at the user's own desktop ("Default") and logs only a change, so an agent that has
# only seen that desktop has written no desktop.gate line: gate_since_start=none. This is supporting
# evidence only; the viewer's picture and input-log show that the agent captures and takes input.
# Pure (lines and agents in, line out) so it can be tested on a made-up log.
function Format-Gate([string[]]$Lines, [object[]]$Agents) {
    if (-not $Lines) { $Lines = @() }
    if (-not $Agents) { $Agents = @() }
    $last = "last='$($Lines | Where-Object { $_ -match ' desktop\.gate ' } | Select-Object -Last 1)'"
    if ($Agents.Count -ne 1) {
        return "h7a.gate error=agents_$($Agents.Count) pids=$(@($Agents | ForEach-Object { $_.ProcessId }) -join ',') $last"
    }
    $a = $Agents[0]
    $start = [datetime]$a.CreationDate
    $head = "h7a.gate agent_pid=$($a.ProcessId) agent_session=$($a.SessionId) agent_started='$($start.ToString('yyyy-MM-dd HH:mm:ss.fff'))'"
    $start = $start.AddTicks(-($start.Ticks % [TimeSpan]::TicksPerMillisecond))
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $from = -1
    for ($i = $Lines.Count - 1; $i -ge 0; $i--) { if ($Lines[$i] -match '^.{23} agent\.identity ') { $from = $i; break } }
    $why = ''
    if ($from -lt 0) { $why = 'no_identity_line' }
    else {
        $t = [datetime]::MinValue
        if (-not [datetime]::TryParseExact($Lines[$from].Substring(0, 23), 'yyyy-MM-dd HH:mm:ss.fff', $inv, [Globalization.DateTimeStyles]::None, [ref]$t)) { $why = 'bad_time' }
        elseif ($t -lt $start) { $why = 'last_identity_older_than_agent' }
        elseif ($Lines[$from] -notmatch " session=$($a.SessionId)( |$)") { $why = 'last_identity_other_session' }
    }
    if ($why) {
        $seen = if ($from -ge 0) { $Lines[$from] } else { 'none' }
        return "$head error=no_identity why=$why last_identity='$seen' gate_since_start='unknown' $last"
    }
    $mine = @($Lines[$from..($Lines.Count - 1)])
    $id = $Lines[$from].Substring(24) -replace '^agent\.identity ', ''
    $gateNow = $mine | Where-Object { $_ -match ' desktop\.gate ' } | Select-Object -Last 1
    $stats = $mine | Where-Object { $_ -match ' stats size=' } | Select-Object -Last 1
    $kv = @{}
    if ($stats) { foreach ($m in [regex]::Matches($stats, '(\w+)=(\S+)')) { $kv[$m.Groups[1].Value] = $m.Groups[2].Value } }
    $counters = @(foreach ($k in 'input', 'input_fail', 'input_dropped', 'input_err', 'capture_fps', 'sent_fps') {
        "$k=$(if ($kv.ContainsKey($k)) { $kv[$k] } else { '?' })" }) -join ' '
    $statsAt = if ($stats) { $stats.Substring(0, 23) } else { 'none' }
    "$head identity='$id' from='$($Lines[$from].Substring(0, 23))' gate_since_start='$(if ($gateNow) { $gateNow } else { 'none' })' stats_at='$statsAt' $counters $last"
}

function Get-Gate {
    if (-not (Test-Path -LiteralPath $HostLog)) { return 'h7a.gate error=no_host_log' }
    $agents = @(Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe'" | Where-Object { $_.CommandLine -match '--agent' })
    # Read after listing the agents, so the agent's first lines are in it when it just started.
    $lines = @(Get-Content -LiteralPath $HostLog)
    Format-Gate $lines $agents
}

# The test picture's key lines (objects with dir 'down'|'up' and vk), in order: key downs, key ups,
# key downs still without their key up at the end (upMissing) and key ups without a key down
# before them (upOnly), per key (vk).
function Get-KeyPairs([object[]]$List) {
    $pend = @{}; $downs = 0; $ups = 0; $upOnly = 0
    foreach ($k in @($List)) {
        if ($null -eq $k) { continue }
        if ($k.dir -eq 'down') { $downs++; if ($pend.ContainsKey($k.vk)) { $pend[$k.vk]++ } else { $pend[$k.vk] = 1 } }
        else { $ups++; if ($pend.ContainsKey($k.vk) -and $pend[$k.vk] -gt 0) { $pend[$k.vk]-- } else { $upOnly++ } }
    }
    $missing = 0; foreach ($v in $pend.Values) { $missing += $v }
    [pscustomobject]@{ downs = $downs; ups = $ups; upMissing = $missing; upOnly = $upOnly }
}

# The keys Windows took (input_keys=) and refused (input_keys_fail=) from stats line $From to stats
# line $To, as the agent counted them. Review of #104 r11 (item 3): the one key-counter check, for
# lock-check (a lock call and a lock at the console alike) and key-count. A line that is there but
# lacks either counter (a host before these counters) adds no_key_counters to $Nv (once), so such a
# host is never PASS. $null when a line or a counter is missing; else taken and fail.
function Get-KeyCounters([object]$From, [object]$To, [Collections.Generic.List[string]]$Nv) {
    $Read = {
        param($s, $k)
        if ($null -ne $s -and [string]$s.m -match "(^|\s)$k=(\S+)") { $w = $Matches[2]; if ($w -match '^\d+$') { return [int64]$w } }
        $null
    }
    $lacking = $false; $v = @{}
    foreach ($p in @(@('from', $From), @('to', $To))) {
        foreach ($k in 'input_keys', 'input_keys_fail') {
            $x = & $Read $p[1] $k
            if ($null -eq $x -and $null -ne $p[1]) { $lacking = $true }
            $v["$($p[0]).$k"] = $x
        }
    }
    if ($lacking -and -not $Nv.Contains('no_key_counters')) { $Nv.Add('no_key_counters') }
    foreach ($x in $v.Values) { if ($null -eq $x) { return $null } }
    [pscustomobject]@{
        taken = $v['to.input_keys'] - $v['from.input_keys']
        fail = $v['to.input_keys_fail'] - $v['from.input_keys_fail']
    }
}

# One lock, judged from the logs (Steps 4.7R and 4.7RH): lock-check. $HostFrom and $SvcFrom are
# the lines host.log and service.log had before the lock (the marker `lock` prints); $CallText is
# the at= time `lock` printed (the lock call), or '' for a lock made at the console (Win+L): then it
# counts from the first lock event after the marker. The run lasts until the first unlock event
# after it (service.log type=unlock or host.log desktop.lock event=8), or the end of the logs.
# $TargetLines: the test picture's log (input-target.log, "HH:mm:ss.fff target...." lines, on the
# run's date): target.still=1 / target.still=0 (`lock` held the picture still, and it moved again),
# target.key down|up vk=<n> ago=<ms> (each key that reached the picture, and how long before the
# line its key message was made: H7aUi.KeyLine) and target.click lines. $Group, for
# a lock call: 'still' (`lock` held the picture still around the call) or 'moving' (`lock -Moving`:
# the picture never stopped). "The gate closed": the first desktop.gate line with input=dropped
# (and capture=paused for frames) after the call, or after the marker for a lock at the console.
# Pure (lines in, lines out) so it can be tested on a made-up log. Rules:
#  FAIL: a capture=on desktop.gate line from the call (or lock event) to the unlock; a frame handed
#    out after the first lock event, or (group still) after the call while the picture stood still
#    from at least 250 ms before the call until the gate closed (the desktop did not change, so
#    such a frame can only come from the lock); capture_total moving after the gate closed;
#    capture_fps above 0.0 in a stats line that counts only time after the lock; no capture=paused
#    line although the session locked; gate lines with input= but none with input=dropped; a new
#    agent in the run, or after the unlock. Input (review of #104 r15, item 1): the gate's own
#    record (gate_seq, gate_sent, gate_refused on the desktop.gate and stats lines, kept under the
#    lock SendInput runs under) puts each SendInput the gate let through in order against the gate
#    line, without the clock: gate_sent moving after that line, before the gate opened again, is a
#    SendInput after the close, of any kind of input (input_sent_after_close; the rules are at the
#    input block below). More
#    keys taken by Windows than keys that reached the picture, from the last stats line before the
#    viewer's typing (a lock call) or before the marker (a lock at the console; review of #104
#    r11, item 3: one check, Get-KeyCounters, for both, and for key-count) to the last stats line
#    of the run (input that did not reach the picture: input_keys= counts a key once SendInput
#    returned success, which means Windows took it into its input stream, not that the picture got
#    it; where it went, another window or the lock screen, is not in these logs), by more than
#    the key downs without their key up in the picture's log (Get-KeyPairs), counting as keys taken input_keys=
#    (the viewer's key downs and key ups Windows took, as the agent counted them; review of #104
#    r10, item 4: no longer input= less pointer_udp, which counts refused moves too and is read
#    apart from input= and input_fail); for a lock at the console, input= moving from the last
#    stats line before the marker too. After an unlock: no capture=on line before the next lock once
#    5 stats lines came after the unlock, or a capture=on line whose input= is not on.
#  NOT_VERIFIED (whatever else passed): no marker, no lock event, no agent.identity line before the
#    run, the gate already closed at the call, no live DDA stream with a moving picture before the
#    call (the best capture_fps in the 6 s before: at least 10), fewer than 5 stats lines after the
#    lock, a gate or stats line without capture_total, no gate record on the gate line or on a
#    line after it (no_gate_record: a host before the record), no input refused after the gate
#    closed (gate_refused not moving: no_input_tried), fewer than 2 of the viewer's own inputs
#    refused after it by input_fail (gate_refused moves for the host's own key and button ups too;
#    review of #104 r16, item 1: no_viewer_input_tried), a desktop.gate or stats line without a
#    record from the gate line to the one that opens input again, or a gate change the record
#    counts there with no desktop.gate line of its own (gate_record_gap; review of #104 r17), or
#    the record going backward (gate_record_backward; review of #104 r16, item 2; the rules of all
#    three are at the input block below).
#    Group still: no picture log, no target.still=1
#    at the call, the picture still for less than 250 ms before the call, moving again before the
#    gate closed or not at all, the last frame within one 16 ms tick of the call, a frame after the
#    call while the picture was not held still. Group moving: the picture held still. A lock call:
#    no key reaching the picture in the 2 s before the call, no quiet stats line before the typing,
#    fewer than 2 of the viewer's inputs refused by the first stats line after the gate closed
#    (input_not_right_after_close).
#    Both kinds of lock (review of #104 r11, item 3): no input_keys= / input_keys_fail= in a stats
#    line the key check reads
#    (no_key_counters: a host before these counters; never PASS), more keys taken than reached the
#    picture by more than the key downs without their key up while a
#    POINTER_SYNC (pointer_sync) or a click came in the counted window (pointer_or_click_in_window:
#    a click can move the focus off the picture), or (a lock call) while the picture lost the focus
#    to another window between the start of the count and the call (picture_lost_focus: its
#    target.focus=0 lines, focus_lost; a key taken then went to that window; with `lock` making
#    the call through the picture nothing in the test opens a window then), more keys taken than reached the picture but by
#    no more than the key downs without their key up (key_up_not_logged: a key up that went to the
#    lock screen and a key up whose line is missing from the picture's log look the same; the
#    picture logs every key up, and Step 4.7K checks that on the machine). Keys Windows refused
#    (input_keys_fail) went nowhere: for the record (keys_fail). A lock at the console: no
#    unlock, or the gate not seen opening after it yet (fewer than 5 stats lines after the unlock).
function Measure-LockRun([string[]]$HostLines, [string[]]$SvcLines, [int]$HostFrom, [int]$SvcFrom, [string]$CallText, [string[]]$TargetLines = @(), [string]$Group = 'still') {
    if (-not $HostLines) { $HostLines = @() }
    if (-not $SvcLines) { $SvcLines = @() }
    if (-not $TargetLines) { $TargetLines = @() }
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $fail = New-Object 'Collections.Generic.List[string]'
    $nv = New-Object 'Collections.Generic.List[string]'
    $evidence = New-Object 'Collections.Generic.List[string]'
    $rows = New-Object 'Collections.Generic.List[object]'
    for ($i = 0; $i -lt $HostLines.Count; $i++) {
        $l = [string]$HostLines[$i]; $t = [datetime]::MinValue
        if ($l.Length -ge 24 -and [datetime]::TryParseExact($l.Substring(0, 23), 'yyyy-MM-dd HH:mm:ss.fff', $inv, [Globalization.DateTimeStyles]::None, [ref]$t)) {
            $rows.Add([pscustomobject]@{ i = $i; t = $t; l = $l; m = $l.Substring(24) })
        }
    }
    $svc = New-Object 'Collections.Generic.List[object]'
    for ($i = 0; $i -lt $SvcLines.Count; $i++) {
        $l = [string]$SvcLines[$i]; $t = [datetime]::MinValue
        if ($l.Length -ge 24 -and [datetime]::TryParseExact($l.Substring(0, 23), 'yyyy-MM-dd HH:mm:ss.fff', $inv, [Globalization.DateTimeStyles]::None, [ref]$t)) {
            $svc.Add([pscustomobject]@{ i = $i; t = $t; l = $l; m = $l.Substring(24) })
        }
    }
    $Ms = { param($a, $b) if ($null -eq $a -or $null -eq $b) { 'none' } else { [string][int][math]::Round(($a - $b).TotalMilliseconds) } }
    $Kv = { param($line, $k) if ($line -match "(^|\s)$k=(\S+)") { $Matches[2] } else { '?' } }
    $Num = { param($line, $k) $v = & $Kv $line $k; if ($v -match '^\d+$') { [int64]$v } else { $null } }
    $Fmt = { param($t) if ($null -eq $t) { 'none' } else { $t.ToString('yyyy-MM-dd HH:mm:ss.fff', $inv) } }
    $mode = if ($CallText) { 'call' } else { 'event' }
    if ($mode -eq 'event') { $Group = 'n/a' }
    $verdict = { if ($fail.Count) { 'FAIL' } elseif ($nv.Count) { 'NOT_VERIFIED' } else { 'PASS' } }
    $Head = { "h7a.lock-check verdict=$(& $verdict) fail=$(if ($fail.Count) { $fail -join ',' } else { 'none' }) not_verified=$(if ($nv.Count) { $nv -join ',' } else { 'none' }) mode=$mode group=$Group" }
    $Once = { param($list, $r) if (-not $list.Contains($r)) { $list.Add($r) } }
    if ($mode -eq 'call' -and @('still', 'moving') -notcontains $Group) { $nv.Add('bad_group'); return @(& $Head) }
    if ($HostFrom -lt 0 -or $HostFrom -gt $HostLines.Count) { $nv.Add('no_host_marker'); return @(& $Head) }
    if ($SvcFrom -lt 0 -or $SvcFrom -gt $SvcLines.Count) { $nv.Add('no_service_marker'); $SvcFrom = $SvcLines.Count }
    $callAt = $null
    if ($mode -eq 'call') {
        $c = [datetime]::MinValue
        if (-not [datetime]::TryParseExact($CallText, "yyyy-MM-dd'T'HH:mm:ss.fff", $inv, [Globalization.DateTimeStyles]::None, [ref]$c)) { $nv.Add('bad_call_time'); return @(& $Head) }
        $callAt = $c
    }
    $newHost = @($rows | Where-Object { $_.i -ge $HostFrom })
    $newSvc = @($svc | Where-Object { $_.i -ge $SvcFrom })
    # The first lock event after the marker: the lock had happened by then.
    $lockEvents = @(@($newSvc | Where-Object { $_.m -match '^service\.session_event type=lock ' }) + @($newHost | Where-Object { $_.m -match '^desktop\.lock event=7\s*$' }) | Sort-Object t)
    $lockAt = if ($lockEvents.Count) { $lockEvents[0].t } else { $null }
    $start = if ($mode -eq 'call') { $callAt } else { $lockAt }
    if ($null -eq $lockAt) { $nv.Add('no_lock_event') }
    elseif ($mode -eq 'call' -and $lockAt -lt $callAt) { $nv.Add('lock_event_before_call') }
    if ($null -eq $start) { return @(& $Head) }
    $unlocks = @(@($newSvc | Where-Object { $_.m -match '^service\.session_event type=unlock ' }) + @($newHost | Where-Object { $_.m -match '^desktop\.lock event=8\s*$' }) |
        Where-Object { $_.t -gt $start } | Sort-Object t)
    $endAt = if ($unlocks.Count) { $unlocks[0].t } else { $null }
    $InRun = { param($r) $r.t -ge $start -and ($null -eq $endAt -or $r.t -lt $endAt) }
    $BeforeEnd = { param($r) $null -eq $endAt -or $r.t -lt $endAt }
    # The agent: its own lines start at the last agent.identity line before the run.
    $ids = @($rows | Where-Object { $_.m -match '^agent\.identity ' -and $_.t -le $start })
    if (-not $ids.Count) { $nv.Add('no_identity'); return @(& $Head) }
    $id = $ids[-1]
    $mine = @($rows | Where-Object { $_.i -ge $id.i })
    $restarts = @($mine | Where-Object { $_.i -gt $id.i -and $_.m -match '^agent\.identity ' -and (& $BeforeEnd $_) }).Count +
        @($newSvc | Where-Object { $_.m -match '^agent\.(ended|started) ' -and $_.t -ge $start -and (& $BeforeEnd $_) }).Count
    if ($restarts) { $fail.Add('agent_restarted') }
    # The test picture's log, on the run's date.
    $marks = New-Object 'Collections.Generic.List[object]'
    $keys = New-Object 'Collections.Generic.List[object]'
    $clicks = New-Object 'Collections.Generic.List[object]'
    $unfocus = New-Object 'Collections.Generic.List[object]'
    foreach ($l in $TargetLines) {
        if ([string]$l -notmatch '^(\d\d:\d\d:\d\d\.\d{3}) (target\.\S+)(.*)$') { continue }
        $tt = $Matches[1]; $what = $Matches[2]; $rest = $Matches[3]; $ts = [TimeSpan]::Zero
        if (-not [TimeSpan]::TryParseExact($tt, 'hh\:mm\:ss\.fff', $inv, [ref]$ts)) { continue }
        $t = $start.Date + $ts
        if ($what -match '^target\.still=([01])$') {
            $v = $Matches[1]
            $c = if ($rest -match '^ caret=(\d)\s*$') { $Matches[1] } else { 'none' }
            $marks.Add([pscustomobject]@{ t = $t; v = $v; c = $c })
        } elseif ($what -eq 'target.key' -and $rest -match '^ (down|up) vk=(\d+)(?: ago=(\d+))?\s*$') {
            $ago = if ($Matches[3]) { [int64]$Matches[3] } else { $null }
            $keys.Add([pscustomobject]@{ t = $t; dir = $Matches[1]; vk = $Matches[2]; ago = $ago })
        } elseif ($what -eq 'target.click') { $clicks.Add([pscustomobject]@{ t = $t }) }
        elseif ($what -eq 'target.focus=0') { $unfocus.Add([pscustomobject]@{ t = $t }) }
    }
    # Group still: the last target.still line at or before the call says 1, from at least 250 ms
    # before it, and the picture moves again only after the gate closed.
    $still = 'n/a'; $stillMs = 'none'; $movingAgainMs = 'none'; $stillCaret = 'n/a'; $m0 = $null; $m1 = $null
    if ($mode -eq 'call') {
        if (-not $TargetLines.Count) { $still = 'no_log'; $nv.Add('no_picture_log') }
        else {
            $m0 = @($marks | Where-Object { $_.t -le $callAt }) | Select-Object -Last 1
            if ($m0 -and $m0.v -eq '1') { $still = '1'; $stillMs = & $Ms $m0.t $callAt; $stillCaret = $m0.c } else { $still = '0'; $m0 = $null }
            $m1 = @($marks | Where-Object { $_.t -gt $callAt -and $_.v -eq '0' }) | Select-Object -First 1
            if ($m1) { $movingAgainMs = & $Ms $m1.t $callAt }
            if ($Group -eq 'still') {
                if ($still -ne '1') { $nv.Add('no_still_record') }
                else {
                    if (($callAt - $m0.t).TotalMilliseconds -lt 250) { $nv.Add('still_too_short_before') }
                    if (-not $m1) { $nv.Add('picture_not_moving_again') }
                }
            } elseif (@($marks | Where-Object { $_.v -eq '1' -and $_.t -ge $callAt.AddSeconds(-10) -and (& $BeforeEnd $_) }).Count) { $nv.Add('picture_held_still') }
        }
    }
    $gates = @($mine | Where-Object { $_.m -match '^desktop\.gate ' })
    $stats = @($mine | Where-Object { $_.m -match '^stats size=' })
    # Before the run: the gate open, a live DDA stream of a moving picture. A lock made at the
    # console counts from the marker (the gate may close on the lock screen before the event).
    $Before = { param($r) if ($mode -eq 'call') { $r.t -lt $callAt } else { $r.i -lt $HostFrom } }
    $gateBefore = @($gates | Where-Object { & $Before $_ }) | Select-Object -Last 1
    if ($gateBefore -and $gateBefore.m -match ' capture=paused ') { $nv.Add('gate_closed_before') }
    $statBefore = @($stats | Where-Object { & $Before $_ }) | Select-Object -Last 1
    $fpsBefore = '?'; $backend = '?'; $inBefore = '?'; $failBefore = '?'
    if (-not $statBefore) { $nv.Add('no_stats_before') }
    else {
        $backend = & $Kv $statBefore.m 'backend'
        $inBefore = & $Kv $statBefore.m 'input'; $failBefore = & $Kv $statBefore.m 'input_fail'
        if ($backend -ne 'dda') { $nv.Add("backend_$backend") }
        # Moving: the best capture_fps of the stats lines in the 6 s up to the last one before the
        # run (in group still the picture stands still for a moment before the call).
        $best = -1.0
        foreach ($s in @($stats | Where-Object { (& $Before $_) -and $_.t -ge $statBefore.t.AddSeconds(-6) })) {
            $v = 0.0
            if ([double]::TryParse((& $Kv $s.m 'capture_fps'), [Globalization.NumberStyles]::Float, $inv, [ref]$v) -and $v -gt $best) { $best = $v }
        }
        $fpsBefore = if ($best -ge 0) { $best.ToString('0.0', $inv) } else { '?' }
        if ($best -lt 10.0) { $nv.Add('not_moving') }
    }
    # The first capture=paused line after the marker (and, for a lock call, at or after the call),
    # and the first input=dropped line.
    $After = { param($r) $r.i -ge $HostFrom -and ($mode -eq 'event' -or $r.t -ge $callAt) -and (& $BeforeEnd $r) }
    $p = @($gates | Where-Object { (& $After $_) -and $_.m -match ' capture=paused ' }) | Select-Object -First 1
    $pIn = @($gates | Where-Object { (& $After $_) -and $_.m -match ' input=dropped ' }) | Select-Object -First 1
    if (-not $pIn -and $null -ne $lockAt) {
        if (@($gates | Where-Object { (& $After $_) -and $_.m -match ' input=' }).Count) { $fail.Add('input_not_dropped') }
        elseif ($p) { $pIn = $p; $nv.Add('no_input_field') }
    }
    $ref = if ($mode -eq 'call') { $callAt } else { $lockAt }
    # Group still: held still until the gate closed (the first capture=paused line, or the lock event).
    $holdTo = if ($p) { $p.t } else { $lockAt }
    $heldToClose = 'n/a'
    if ($Group -eq 'still' -and $m0) {
        $heldToClose = if ($m1 -and $null -ne $holdTo -and $m1.t -le $holdTo) { '0' } else { '1' }
        if ($heldToClose -eq '0') { $nv.Add('moved_before_pause') }
    }
    $heldStill = $Group -eq 'still' -and $null -ne $m0 -and ($callAt - $m0.t).TotalMilliseconds -ge 250 -and $heldToClose -eq '1'
    $pausedMs = 'none'; $pDesk = '?'; $pWhy = '?'; $pLocked = '?'; $pScreen = '?'
    $winlogon = 0; $defMs = 'n/a'; $defWhy = 'n/a'; $defLocked = 'n/a'; $defScreen = 'n/a'; $flagBeforeDefault = 'n/a'
    $framesAtPause = 'missing'; $lastFrame = 'missing'; $lastMs = 'none'; $lastVsLockMs = 'none'; $moved = 0; $frameAfterCall = 'n/a'
    if (-not $p) { if ($null -ne $lockAt) { $fail.Add('gate_not_paused') } }
    else {
        $pausedMs = & $Ms $p.t $ref
        $pDesk = & $Kv $p.m 'input_desktop'; $pWhy = & $Kv $p.m 'why'; $pLocked = & $Kv $p.m 'locked'; $pScreen = & $Kv $p.m 'lock_screen'
        $sincePause = @($gates | Where-Object { $_.i -ge $p.i -and (& $BeforeEnd $_) })
        foreach ($g in $sincePause) { $evidence.Add("h7a.lock-check gate $($g.l)") }
        $w = @($sincePause | Where-Object { $_.m -match ' input_desktop=Winlogon ' }) | Select-Object -First 1
        if ($w) {
            $winlogon = 1
            $def = @($sincePause | Where-Object { $_.i -gt $w.i -and $_.m -match ' input_desktop=Default ' }) | Select-Object -First 1
            $defaultAt = if ($def) { $def.i } else { [int]::MaxValue }
            $flagBeforeDefault = if (@($sincePause | Where-Object { $_.i -le $defaultAt -and ($_.m -match ' locked=1 ' -or $_.m -match ' lock_screen=1(\s|$)') }).Count) { 1 } else { 0 }
            if ($def) {
                $defMs = & $Ms $def.t $ref
                $defWhy = & $Kv $def.m 'why'; $defLocked = & $Kv $def.m 'locked'; $defScreen = & $Kv $def.m 'lock_screen'
            } else { $defMs = 'none'; $defWhy = 'none'; $defLocked = 'none'; $defScreen = 'none' }
        }
        if ($p.m -match ' capture_total=(\d+) capture_last=(\S+)') {
            $framesAtPause = $Matches[1]; $lastFrame = $Matches[2]
            $lf = [datetime]::MinValue
            if ([datetime]::TryParseExact($lastFrame, "yyyy-MM-dd'T'HH:mm:ss.fff", $inv, [Globalization.DateTimeStyles]::None, [ref]$lf)) {
                if ($mode -eq 'call') { $lastMs = & $Ms $lf $callAt; $frameAfterCall = [string][int]($lf -gt $callAt) }
                if ($null -ne $lockAt) { $lastVsLockMs = & $Ms $lf $lockAt }
                if ($null -ne $lockAt -and $lf -gt $lockAt) { $fail.Add('frame_after_lock') }
                elseif ($mode -eq 'call' -and $lf -gt $callAt) {
                    # Group moving: the picture changed then too; recorded (frame_after_call=1), not judged.
                    if ($heldStill) { $fail.Add('frame_after_call') }
                    elseif ($Group -eq 'still') { $nv.Add('frame_after_call_picture_not_still') }
                }
                elseif ($mode -eq 'call' -and $Group -eq 'still' -and $lf -gt $callAt.AddMilliseconds(-16)) { $nv.Add('frame_within_tick_of_call') }
            } elseif ($lastFrame -eq 'none') { $nv.Add('no_frame') }
            else { $nv.Add('bad_capture_last') }
            foreach ($r in @($mine | Where-Object { $_.i -gt $p.i -and (& $BeforeEnd $_) -and $_.m -match '^(desktop\.gate |stats size=)' })) {
                if ($r.m -notmatch ' capture_total=(\d+)(\s|$)') { & $Once $nv 'no_capture_total' }
                elseif ($Matches[1] -ne $framesAtPause) { $moved++ }
            }
            if ($moved) { $fail.Add('total_moved') }
        } else { $nv.Add('no_capture_total') }
    }
    $on = @($gates | Where-Object { & $InRun $_ } | Where-Object { $_.m -match ' capture=on ' })
    foreach ($g in $on) { if (-not $evidence.Contains("h7a.lock-check gate $($g.l)")) { $evidence.Add("h7a.lock-check gate $($g.l)") } }
    if ($on.Count) { $fail.Add('capture_on') }
    # stats lines that count only time after the lock: the stats line before them is at or after it.
    $afterLock = 0; $fpsNotZero = 0; $prev = $null; $statLast = $null
    foreach ($s in $stats) {
        if (& $InRun $s) {
            $statLast = $s
            if ($null -ne $lockAt -and $null -ne $prev -and $prev.t -ge $lockAt) {
                $afterLock++
                if ($s.m -notmatch ' capture_fps=0\.0 ') { $fpsNotZero++; $evidence.Add("h7a.lock-check fps $($s.l)") }
            }
        }
        $prev = $s
    }
    if ($fpsNotZero) { $fail.Add('fps_after_lock') }
    if ($afterLock -lt 5) { $nv.Add('few_stats_after_lock') }
    # The viewer's input, counted from the last stats line before the call (or marker): for the
    # record; for a lock at the console input= must not move.
    $inAfter = '?'; $failAfter = '?'; $errAfter = '?'; $inSent = '?'; $failDelta = '?'
    if ($statLast) { $inAfter = & $Kv $statLast.m 'input'; $failAfter = & $Kv $statLast.m 'input_fail'; $errAfter = & $Kv $statLast.m 'input_err' }
    if ($inBefore -match '^\d+$' -and $inAfter -match '^\d+$' -and $failBefore -match '^\d+$' -and $failAfter -match '^\d+$') {
        $inSent = [string]([int64]$inAfter - [int64]$inBefore); $failDelta = [string]([int64]$failAfter - [int64]$failBefore)
        if ($mode -eq 'event' -and [int64]$inSent -ne 0) { $fail.Add('input_sent') }
    } else { $nv.Add('no_input_counters') }
    # After the gate closed (input=dropped). Review of #104 r15 (item 1): judged by the gate's own
    # record, not the clock. Under the lock SendInput runs under (desktop_gate_win.hpp, openLocked
    # and inject; frame_slot.hpp, injectUnder and GateRecord), gate_seq moves by one at each
    # desktop.gate line, at each SendInput the gate let through (gate_sent, counted whether or not
    # Windows took the events) and at each input it refused because it was closed (gate_refused).
    # Each desktop.gate line carries the record as of that line, and each stats line the record as
    # it read it (before logf reads the clock). So the gate line's gate_sent counts every SendInput
    # made before it and nothing more, a refusal by the call that closed the gate counts after it,
    # and a stats line with a gate_seq below the gate line's was read before the close, whatever
    # its time. The closed span: from the gate line to the next desktop.gate line with input=on,
    # that line included (the gate open again, which counts the sends before it), or to this
    # agent's last line (up to a new agent.identity line: a new agent counts from 0).
    #  - gate_sent above the gate line's on any line of the span with a record: a SendInput after
    #    the close, of any kind of input (FAIL input_sent_after_close), whatever the checks below
    #    find (a send seen is a send).
    #  - Review of #104 r16 (item 2): a desktop.gate or stats line of the span without a record (the
    #    record stops before the end of the test or before the line that opens input again):
    #    NOT_VERIFIED gate_record_gap. The record going backward on this agent's lines, from its
    #    agent.identity line to the end of the span: NOT_VERIFIED gate_record_backward. A
    #    desktop.gate line is logged under the lock its record moves under, so its gate_seq is above
    #    that of every line before it; the stats lines come from one thread, each reading the record
    #    before it is logged, so a stats line's gate_seq is not below the stats line's before it (it
    #    may be below a gate line logged before it: read before that line, logged after); and in
    #    gate_seq order gate_sent, gate_refused and the gate lines (gate_seq less both) never go down.
    #  - Review of #104 r17: a gate change the record counts with no desktop.gate line of its own (a
    #    reopen and a close again missing from the log, say): NOT_VERIFIED gate_record_gap. The
    #    record counts this agent's desktop.gate lines (gate_seq less gate_sent and gate_refused: the
    #    agent's n-th gate line carries n), and each line is logged under the lock the count moves
    #    under, so the line with a count is in the log before any line whose record has that count;
    #    a stats line can be logged after gate lines it did not count (read before them, logged
    #    late), never before one it counted. So each count above the gate line's, up to the highest
    #    count on a line of the span, needs a desktop.gate line with a record of this agent after
    #    the gate line carrying it.
    #  - gate_refused not above the gate line's by the end of the span: no input tried after the
    #    close (NOT_VERIFIED no_input_tried).
    #  - Review of #104 r16 (item 1): the viewer's own input refused after the close. gate_refused
    #    also moves when the host lets go of a key or button itself (inputRetryLoop, a close or an
    #    expire: InputInjector::upKey and upButton), which none of the viewer's counters count.
    #    input_fail moves only for the viewer's input Windows did not take (refused by the gate, or
    #    sent and not taken), input= for the viewer's input Windows took, once per input after the
    #    gate let it through. From B (this agent's last stats line before the gate line with a
    #    record and both counters) to S (a stats line of the span read after the gate line and
    #    logged before the span's last line with a record, so that line's record counts every
    #    SendInput made before S read its counters):
    #      refused after the close >= (input_fail at S less at B)
    #        less max(0, (gate_sent at the gate line less at B) less (input= at S less at B))
    #        less (gate_refused at the gate line less at B).
    #    The second term bounds the viewer's sends Windows did not take: with gate_sent not moving
    #    after the close, they all went before the gate line, and each input= stands for at least
    #    one of those sends, one Windows took.
    #    The third bounds the refusals before the close. All the viewer's input, its counter
    #    included, runs under one lock (InputClaims::frameIfLive and udpMove, host_protocol.hpp), so
    #    at most one of it is under way while B reads the record and then the counters, and the
    #    bound can be one too high: viewer_tried_after_close (at the last such S) below 2, or no B,
    #    S or counters: NOT_VERIFIED no_viewer_input_tried; a lock call: below 2 at the first such
    #    S (first_interval_tried): NOT_VERIFIED input_not_right_after_close.
    #  - no record on the gate line, or no line of the span with one (a host before the record):
    #    NOT_VERIFIED no_gate_record; then none of the above is judged, and the run is never PASS.
    # The picture's key lines after the gate line are for the record only: a key whose message was
    # made after the line while gate_sent did not move was sent before it and delivered late.
    $closedMs = 'none'; $recClose = 'none'; $recLast = 'none'; $lastFrom = 'none'
    $sentAfter = 'n/a'; $triedAfter = 'n/a'; $viewerTried = 'n/a'; $firstTried = 'n/a'
    $keysQueuedAfter = 'n/a'; $keysAtClose = 'n/a'; $keysNoTime = 'n/a'; $lastKeyMs = 'n/a'
    if ($pIn) {
        $closedMs = & $Ms $pIn.t $ref
        $Rec = {
            param($line)
            if ($line -match '(^|\s)gate_seq=(\d+) gate_sent=(\d+) gate_refused=(\d+)(\s|$)') {
                [pscustomobject]@{ seq = [int64]$Matches[2]; sent = [int64]$Matches[3]; refused = [int64]$Matches[4] }
            } else { $null }
        }
        $RecText = { param($x) "$($x.seq)/$($x.sent)/$($x.refused)" }
        $c0 = & $Rec $pIn.m
        $snaps = New-Object 'Collections.Generic.List[object]'
        if ($null -ne $c0) {
            $recClose = & $RecText $c0
            $nextId = @($mine | Where-Object { $_.i -gt $pIn.i -and $_.m -match '^agent\.identity ' }) | Select-Object -First 1
            $span = @($mine | Where-Object { $_.i -gt $pIn.i -and ($null -eq $nextId -or $_.i -lt $nextId.i) -and $_.m -match '^(desktop\.gate |stats size=)' })
            $reopenAt = @($span | Where-Object { $_.m -match '^desktop\.gate ' -and $_.m -match ' input=on ' }) | Select-Object -First 1
            $closed = @($span | Where-Object { $null -eq $reopenAt -or $_.i -le $reopenAt.i })
            foreach ($r in $closed) {
                $x = & $Rec $r.m
                if ($null -eq $x) { continue }
                if ($x.seq -lt $c0.seq) { continue }
                $snaps.Add([pscustomobject]@{ r = $r; x = $x; stats = $r.m -match '^stats size=' })
            }
            $gGap = @($closed | Where-Object { $null -eq (& $Rec $_.m) }) | Select-Object -First 1
            if ($gGap) { $nv.Add('gate_record_gap'); $evidence.Add("h7a.lock-check gate_record_gap $($gGap.l)") }
            # Every gate change counted on the span's lines has its own desktop.gate line (the rule above).
            $gLines = { param($x) $x.seq - $x.sent - $x.refused }
            $gHave = New-Object 'Collections.Generic.HashSet[int64]'
            foreach ($r in $span) {
                if ($r.m -notmatch '^desktop\.gate ') { continue }
                $x = & $Rec $r.m
                if ($null -ne $x) { [void]$gHave.Add((& $gLines $x)) }
            }
            $gHi = & $gLines $c0; $gHiAt = $null
            foreach ($r in $closed) {
                $x = & $Rec $r.m
                if ($null -ne $x -and (& $gLines $x) -gt $gHi) { $gHi = & $gLines $x; $gHiAt = $r }
            }
            $gWant = (& $gLines $c0) + 1
            foreach ($gv in @($gHave | Where-Object { $_ -ge $gWant -and $_ -le $gHi } | Sort-Object)) { if ($gv -ne $gWant) { break }; $gWant++ }
            if ($gWant -le $gHi) { & $Once $nv 'gate_record_gap'; $evidence.Add("h7a.lock-check gate_record_gap gate_line=$gWant of=$gHi $($gHiAt.l)") }
            # Backward: this agent's lines with a record, from its agent.identity line to the span's end.
            $gEnd = if ($closed.Count) { $closed[-1].i } else { $pIn.i }
            $gRecs = @(foreach ($r in $mine) {
                    if ($r.i -gt $gEnd -or $r.m -notmatch '^(desktop\.gate |stats size=)') { continue }
                    $x = & $Rec $r.m
                    if ($null -ne $x) { [pscustomobject]@{ r = $r; x = $x; gate = $r.m -match '^desktop\.gate ' } }
                })
            $gBack = $null; $gTop = [int64]-1; $gPrevStat = [int64]-1
            foreach ($q in $gRecs) {
                if (($q.gate -and $q.x.seq -le $gTop) -or (-not $q.gate -and $q.x.seq -lt $gPrevStat)) { $gBack = $q; break }
                if (-not $q.gate) { $gPrevStat = $q.x.seq }
                if ($q.x.seq -gt $gTop) { $gTop = $q.x.seq }
            }
            if (-not $gBack) {
                $gBySeq = @($gRecs | Sort-Object { $_.x.seq })
                for ($gk = 1; $gk -lt $gBySeq.Count; $gk++) {
                    $ga = $gBySeq[$gk - 1].x; $gb = $gBySeq[$gk].x
                    if ($gb.sent -lt $ga.sent -or $gb.refused -lt $ga.refused -or ($gb.seq - $gb.sent - $gb.refused) -lt ($ga.seq - $ga.sent - $ga.refused)) { $gBack = $gBySeq[$gk]; break }
                }
            }
            if ($gBack) { $nv.Add('gate_record_backward'); $evidence.Add("h7a.lock-check gate_record_backward $($gBack.r.l)") }
        }
        if (-not $snaps.Count) { $nv.Add('no_gate_record') }
        else {
            $last = $snaps[0]
            foreach ($q in $snaps) { if ($q.x.seq -gt $last.x.seq) { $last = $q } }
            $recLast = & $RecText $last.x
            $lastFrom = if ($last.stats) { 'stats' } elseif ($last.r.m -match ' input=on ') { 'reopen' } else { 'gate' }
            $sentAfter = $last.x.sent - $c0.sent
            $triedAfter = $last.x.refused - $c0.refused
            if ($sentAfter -gt 0) {
                $fail.Add('input_sent_after_close')
                $q = @($snaps | Where-Object { $_.x.sent -gt $c0.sent }) | Select-Object -First 1
                $evidence.Add("h7a.lock-check gate_sent_after_close $($q.r.l)")
            }
            # The viewer's own input refused after the close: B to S (the rule above).
            $gCnt = { param($line) $a = & $Num $line 'input'; $b = & $Num $line 'input_fail'; if ($null -ne $a -and $null -ne $b) { [pscustomobject]@{ in = $a; fail = $b } } else { $null } }
            $gBase = $null
            foreach ($s in @($stats | Where-Object { $_.i -lt $pIn.i })) {
                $x = & $Rec $s.m; $gn = & $gCnt $s.m
                if ($null -ne $x -and $null -ne $gn) { $gBase = [pscustomobject]@{ x = $x; n = $gn } }
            }
            $gCover = @($closed | Where-Object { $null -ne (& $Rec $_.m) }) | Select-Object -Last 1
            $gViewer = {
                param($q)
                $gn = & $gCnt $q.r.m
                if ($null -eq $gBase -or $null -eq $gn) { return 'none' }
                $gd = ($c0.sent - $gBase.x.sent) - ($gn.in - $gBase.n.in)
                if ($gd -lt 0) { $gd = 0 }
                [string](($gn.fail - $gBase.n.fail) - $gd - ($c0.refused - $gBase.x.refused))
            }
            $gS = @($snaps | Where-Object { $_.stats -and $_.r.i -lt $gCover.i })
            $viewerTried = 'none'; $firstTried = 'none'
            if ($gS.Count) { $viewerTried = & $gViewer $gS[-1]; $firstTried = & $gViewer $gS[0] }
            $Two = { param($t) $t -match '^\d+$' -and [int64]$t -ge 2 }
            if ($triedAfter -le 0) { $nv.Add('no_input_tried') }
            elseif (-not (& $Two $viewerTried)) { $nv.Add('no_viewer_input_tried') }
            elseif ($mode -eq 'call' -and -not (& $Two $firstTried)) { $nv.Add('input_not_right_after_close') }
        }
        # Each key the picture logged before the end, by when its message was made: its line's time
        # less ago= (H7aUi.KeyLine), against the gate line. For the record only (the gate's record
        # above decides): made less than 33 ms from the line either way (keys_at_close: two steps of
        # up to 16 ms, the tick count's and the clock's, and 1 ms of rounding), 33 ms or more after
        # it (keys_queued_after_close), or no ago= or one over 10 s (keys_no_time: another picture,
        # a stale message time). last_key_queued_ms: when the last message was made, against that line.
        $keysQueuedAfter = 0; $keysAtClose = 0; $keysNoTime = 0; $lastKey = $null
        $byOrder = @{ queued_after_close = (New-Object 'Collections.Generic.List[string]'); at_close = (New-Object 'Collections.Generic.List[string]'); no_time = (New-Object 'Collections.Generic.List[string]') }
        foreach ($k in @($keys | Where-Object { & $BeforeEnd $_ })) {
            $dTaken = $null
            if ($null -ne $k.ago -and $k.ago -le 10000) {
                $dTaken = ($k.t.AddMilliseconds(-$k.ago) - $pIn.t).TotalMilliseconds
                if ($null -eq $lastKey -or $dTaken -gt $lastKey) { $lastKey = $dTaken }
            }
            if ($k.t -lt $pIn.t) { continue }
            if ($null -eq $dTaken) { $ord = 'no_time'; $keysNoTime++ }
            elseif ($dTaken -ge 33) { $ord = 'queued_after_close'; $keysQueuedAfter++ }
            elseif ($dTaken -gt -33) { $ord = 'at_close'; $keysAtClose++ }
            else { continue }
            $agoS = if ($null -ne $k.ago) { [string]$k.ago } else { 'none' }
            $tm = if ($null -ne $dTaken) { [string][int][math]::Round($dTaken) } else { 'none' }
            $byOrder[$ord].Add("h7a.lock-check picture_key $ord $($k.t.ToString('HH:mm:ss.fff', $inv)) $($k.dir) vk=$($k.vk) ago=$agoS queued_ms=$tm")
        }
        $lastKeyMs = if ($null -ne $lastKey) { [string][int][math]::Round($lastKey) } else { 'none' }
        foreach ($el in @(@($byOrder['queued_after_close']) + @($byOrder['at_close']) + @($byOrder['no_time']) | Select-Object -First 5)) { $evidence.Add($el) }
    }
    # Every key Windows took from the start of the key window to the last stats line of the run
    # must have reached the picture. A lock call: the viewer typed over the call (viewer-stream);
    # the window starts at the last quiet stats line before that typing. Review of #104 r11 (item
    # 3): a lock at the console gets the same check (Get-KeyCounters, as key-count too), from the
    # last stats line before the marker; a key the viewer types while it is locked must reach
    # neither Windows nor the picture.
    $typingFrom = $null; $typingTo = $null; $taken = 'n/a'; $seen = 'n/a'; $keysBefore = 'n/a'; $keysToClose = 'n/a'; $clk = 'n/a'
    $moves = 'n/a'; $syncs = 'n/a'; $keysTaken = 'n/a'; $keysFail = 'n/a'
    $pDowns = 'n/a'; $pUps = 'n/a'; $upMissing = 'n/a'; $focusLost = 'n/a'
    $sa = $null
    if ($mode -eq 'call') {
        $kc = @($keys | Where-Object { $_.t -le $callAt })
        $keysBefore = @($kc | Where-Object { $_.t -ge $callAt.AddSeconds(-2) }).Count
        if (-not $keysBefore) { $nv.Add('input_not_before_call') }
        if ($pIn) { $keysToClose = @($keys | Where-Object { $_.t -gt $callAt -and $_.t -le $pIn.t }).Count }
        if ($kc.Count) {
            # Back from the last key before the call while the keys come less than 1.5 s apart.
            $j = $kc.Count - 1
            while ($j -gt 0 -and ($kc[$j].t - $kc[$j - 1].t).TotalMilliseconds -lt 1500) { $j-- }
            $k0 = $kc[$j]; $kPrev = if ($j -gt 0) { $kc[$j - 1] } else { $null }
            $sa = @($stats | Where-Object { $_.t -le $k0.t.AddMilliseconds(-200) -and ($null -eq $kPrev -or $_.t -ge $kPrev.t.AddMilliseconds(200)) }) | Select-Object -Last 1
            if (-not $sa) { $nv.Add('no_quiet_stats_before_typing') }
        }
    } else { $sa = $statBefore }
    if ($sa -and $statLast) {
        $typingFrom = $sa.t; $typingTo = $statLast.t
        # For the record only: input= (every event), the pointer counters.
        $x = & $Num $statLast.m 'input'; $y = & $Num $sa.m 'input'; if ($null -ne $x -and $null -ne $y) { $taken = $x - $y }
        $x = & $Num $statLast.m 'pointer_udp'; $y = & $Num $sa.m 'pointer_udp'; if ($null -ne $x -and $null -ne $y) { $moves = $x - $y }
        $x = & $Num $statLast.m 'pointer_sync'; $y = & $Num $sa.m 'pointer_sync'; if ($null -ne $x -and $null -ne $y) { $syncs = $x - $y }
        $inWin = @($keys | Where-Object { $_.t -gt $sa.t -and (& $BeforeEnd $_) })
        $seen = $inWin.Count
        $kp = Get-KeyPairs $inWin
        $pDowns = $kp.downs; $pUps = $kp.ups; $upMissing = $kp.upMissing
        $clk = @($clicks | Where-Object { $_.t -gt $sa.t -and (& $BeforeEnd $_) }).Count
        # A lock call: the picture losing the focus from the start of the count to the call (the
        # lock itself may take it after the call).
        if ($mode -eq 'call') { $focusLost = @($unfocus | Where-Object { $_.t -gt $sa.t -and $_.t -le $callAt }).Count }
        # Review of #104 r10 (item 4): the keys Windows took, as the agent counted them
        # (input_keys=), against the keys that reached the picture.
        $kn = Get-KeyCounters $sa $statLast $nv
        if ($null -ne $kn) {
            $keysTaken = $kn.taken; $keysFail = $kn.fail
            # Up to one key up per key down without one in the picture's log may be missing
            # from it, not from the picture: not judged. More than that is input that went
            # somewhere else, unless a click (or a POINTER_SYNC, which can carry one) may
            # have moved the focus.
            if ($keysTaken - $seen -gt $kp.upMissing) {
                if ((($syncs -is [int64]) -and $syncs -gt 0) -or $clk -gt 0) { $nv.Add('pointer_or_click_in_window') }
                elseif (($focusLost -is [int]) -and $focusLost -gt 0) { $nv.Add('picture_lost_focus') }
                else { $fail.Add('input_not_in_picture') }
            } elseif ($keysTaken -gt $seen) { $nv.Add('key_up_not_logged') }
        }
    } else {
        # No key window (other reasons say why): a stats line that is there still needs the counters.
        $null = Get-KeyCounters $sa $statLast $nv
    }
    # After an unlock (a lock at the console; a lock call that a person unlocked): the same agent
    # opens the gate again (capture=on, input=on) before the next lock.
    $extra = ''
    if ($null -ne $endAt -or $mode -eq 'event') {
        $reopen = 'none'; $reopenInput = 'none'; $fpsReopen = 'none'; $inReopen = 'none'; $newAgent = 'unknown'
        if ($null -eq $endAt) { $nv.Add('no_unlock') }
        else {
            $nextLock = @(@($svc | Where-Object { $_.m -match '^service\.session_event type=lock ' }) + @($rows | Where-Object { $_.m -match '^desktop\.lock event=7\s*$' }) |
                Where-Object { $_.t -gt $endAt } | Sort-Object t) | Select-Object -First 1
            $Upto = { param($r) $r.t -ge $endAt -and ($null -eq $nextLock -or $r.t -lt $nextLock.t) }
            $newAgent = if (@($rows | Where-Object { (& $Upto $_) -and $_.m -match '^agent\.identity ' }).Count + @($svc | Where-Object { (& $Upto $_) -and $_.m -match '^agent\.(ended|started) ' }).Count) { 'new' } else { 'same' }
            if ($newAgent -eq 'new') { $fail.Add('agent_after_unlock') }
            $o = @($gates | Where-Object { (& $Upto $_) -and $_.m -match ' capture=on ' }) | Select-Object -First 1
            $statsAfter = @($stats | Where-Object { & $Upto $_ })
            if ($o) {
                $reopen = & $Ms $o.t $endAt; $reopenInput = & $Kv $o.m 'input'
                $evidence.Add("h7a.lock-check reopen $($o.l)")
                if ($reopenInput -ne 'on') { $fail.Add('input_not_reopened') }
                # For the record: frames and input after the gate opened again.
                $best = -1.0; $pr = $null; $firstIn = $null; $lastIn = $null
                foreach ($s in $statsAfter) {
                    if ($s.t -lt $o.t) { $pr = $s; continue }
                    $v = 0.0
                    if ($null -ne $pr -and $pr.t -ge $o.t -and [double]::TryParse((& $Kv $s.m 'capture_fps'), [Globalization.NumberStyles]::Float, $inv, [ref]$v) -and $v -gt $best) { $best = $v }
                    $x = & $Num $s.m 'input'
                    if ($null -ne $x) { if ($null -eq $firstIn) { $firstIn = $x }; $lastIn = $x }
                    $pr = $s
                }
                $fpsReopen = if ($best -ge 0) { $best.ToString('0.0', $inv) } else { 'none' }
                $inReopen = if ($null -ne $firstIn) { [string]($lastIn - $firstIn) } else { 'none' }
            } elseif ($newAgent -ne 'new') {
                if ($statsAfter.Count -ge 5) { $fail.Add('not_reopened') } else { $nv.Add('reopen_not_seen') }
            }
        }
        $extra = " unlock_at=$(& $Fmt $endAt) reopen_ms=$reopen reopen_input=$reopenInput fps_after_reopen=$fpsReopen input_after_reopen=$inReopen agent_after_unlock=$newAgent"
        if ($mode -eq 'event') { $extra += ' not_covered=before_first_lock_event' }
    }
    @(& $Head) + @(
        "h7a.lock-check paused_ms=$pausedMs input_desktop=$pDesk why=$pWhy locked=$pLocked lock_screen=$pScreen winlogon=$winlogon default_ms=$defMs default_why=$defWhy default_locked=$defLocked default_lock_screen=$defScreen lock_flag_before_default=$flagBeforeDefault",
        "h7a.lock-check capture_on=$($on.Count) frames_at_pause=$framesAtPause last_frame=$lastFrame last_frame_ms=$lastMs frame_after_call=$frameAfterCall last_frame_vs_lock_ms=$lastVsLockMs total_moved=$moved stats_after_lock=$afterLock fps_not_zero=$fpsNotZero",
        "h7a.lock-check input_sent=$inSent input_fail_delta=$failDelta input_before=$inBefore input_after=$inAfter input_fail_before=$failBefore input_fail_after=$failAfter input_err=$errAfter",
        "h7a.lock-check input_closed_ms=$closedMs gate_at_close=$recClose gate_last=$recLast gate_last_from=$lastFrom sent_after_close=$sentAfter tried_after_close=$triedAfter viewer_tried_after_close=$viewerTried first_interval_tried=$firstTried keys_queued_after_close=$keysQueuedAfter keys_at_close=$keysAtClose keys_no_time=$keysNoTime last_key_queued_ms=$lastKeyMs typing_from=$(& $Fmt $typingFrom) typing_to=$(& $Fmt $typingTo) taken=$taken keys_taken=$keysTaken keys_fail=$keysFail picture_keys=$seen picture_downs=$pDowns picture_ups=$pUps up_missing=$upMissing keys_before_call=$keysBefore keys_call_to_close=$keysToClose pointer_moves=$moves pointer_sync=$syncs clicks=$clk focus_lost=$focusLost",
        "h7a.lock-check called_at=$(& $Fmt $callAt) lock_at=$(& $Fmt $lockAt) lock_ms=$(if ($mode -eq 'call') { & $Ms $lockAt $callAt } else { 'n/a' }) end=$(if ($null -ne $endAt) { 'unlock' } else { 'log_end' }) identity_at=$(& $Fmt $id.t) agent_restarted=$restarts fps_before=$fpsBefore backend=$backend picture_still=$still still_ms=$stillMs still_caret=$stillCaret moving_again_ms=$movingAgainMs held_to_close=$heldToClose$extra"
    ) + @($evidence)
}

# One burst of typing into the test picture, counted on both sides (Step 4.7K): key-count. The
# burst: the last target.key lines of $TargetLines (input-target.log, "HH:mm:ss.fff target...."
# lines, on the date of the last host.log line) that come less than 1.5 s apart. Windows' side:
# input= (each key down and each key up the agent sent) from the last stats line at least 200 ms
# before the burst's first key (and 200 ms after the key before it) to the first stats line at
# least 200 ms after its last key. keys_taken: input_keys= (the viewer's key downs and key ups the
# agent sent and Windows took, counted by the agent itself, one counter, nothing else in it) over
# the same two stats lines. Review of #104 r10 (item 4): input= less pointer_udp is not used any
# more. pointer_udp counts every move the agent passed on, refused ones too, and the stats line
# reads it apart from input= and input_fail, so one move too many there hid one key that did not
# reach the picture. input=, input_fail=, pointer_udp= and pointer_sync= stay in the output for the
# record. $Group 'still': the picture was held still (still-on) all through the burst; 'moving':
# it was not. Pure (lines in, lines out). Rules:
#  FAIL: a key down without its key up (key_up_missing) or a key up without its key down
#    (key_down_missing) in the picture's log; keys_taken more or less than the picture's key downs
#    and key ups together (counts_differ), unless a click or a POINTER_SYNC came in between or a
#    key was refused (below); group still: the text changing during the burst (text_while_still).
#  NOT_VERIFIED (whatever else passed): no key in the picture's log, no stats line before or after
#    the burst as above, no input_keys= / input_keys_fail= in them (no_key_counters: a host before
#    these counters; the same check as lock-check's, Get-KeyCounters), a new agent in between,
#    input_keys_fail moving (input_refused: a key Windows refused, and a key up it refused is sent
#    again later outside input_keys=), keys_taken not the picture's count while a click or a
#    POINTER_SYNC came in between
#    (pointer_or_click_in_window: a click can move the focus off the picture's text box), or while
#    the picture lost the focus to another window in between (picture_lost_focus: its
#    target.focus=0 lines, focus_lost; a key taken then went to that window); group
#    still: no target.still=1 before the first key, or target.still=0 before the last one; group
#    moving: the picture held still in the burst, or no text change.
function Measure-KeyCount([string[]]$HostLines, [string[]]$TargetLines, [string]$Group = 'still') {
    if (-not $HostLines) { $HostLines = @() }
    if (-not $TargetLines) { $TargetLines = @() }
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $fail = New-Object 'Collections.Generic.List[string]'
    $nv = New-Object 'Collections.Generic.List[string]'
    $Head = { "h7a.key-count verdict=$(if ($fail.Count) { 'FAIL' } elseif ($nv.Count) { 'NOT_VERIFIED' } else { 'PASS' }) fail=$(if ($fail.Count) { $fail -join ',' } else { 'none' }) not_verified=$(if ($nv.Count) { $nv -join ',' } else { 'none' }) group=$Group" }
    if (@('still', 'moving') -notcontains $Group) { $nv.Add('bad_group'); return @(& $Head) }
    $rows = New-Object 'Collections.Generic.List[object]'
    for ($i = 0; $i -lt $HostLines.Count; $i++) {
        $l = [string]$HostLines[$i]; $t = [datetime]::MinValue
        if ($l.Length -ge 24 -and [datetime]::TryParseExact($l.Substring(0, 23), 'yyyy-MM-dd HH:mm:ss.fff', $inv, [Globalization.DateTimeStyles]::None, [ref]$t)) {
            $rows.Add([pscustomobject]@{ i = $i; t = $t; l = $l; m = $l.Substring(24) })
        }
    }
    if (-not $rows.Count) { $nv.Add('no_host_lines'); return @(& $Head) }
    $Kv = { param($line, $k) if ($line -match "(^|\s)$k=(\S+)") { $Matches[2] } else { '?' } }
    $Num = { param($line, $k) $v = & $Kv $line $k; if ($v -match '^\d+$') { [int64]$v } else { $null } }
    $Fmt = { param($t) if ($null -eq $t) { 'none' } else { $t.ToString('yyyy-MM-dd HH:mm:ss.fff', $inv) } }
    $hostEnd = $rows[$rows.Count - 1].t
    $marks = New-Object 'Collections.Generic.List[object]'
    $ks = New-Object 'Collections.Generic.List[object]'
    $clicks = New-Object 'Collections.Generic.List[object]'
    $texts = New-Object 'Collections.Generic.List[object]'
    $unfocus = New-Object 'Collections.Generic.List[object]'
    foreach ($l in $TargetLines) {
        if ([string]$l -notmatch '^(\d\d:\d\d:\d\d\.\d{3}) (target\.\S+)(.*)$') { continue }
        $tt = $Matches[1]; $what = $Matches[2]; $rest = $Matches[3]; $ts = [TimeSpan]::Zero
        if (-not [TimeSpan]::TryParseExact($tt, 'hh\:mm\:ss\.fff', $inv, [ref]$ts)) { continue }
        # On the date of the last host.log line; a time later than an hour after it is the day before.
        $t = $hostEnd.Date + $ts
        if ($t -gt $hostEnd.AddHours(1)) { $t = $t.AddDays(-1) }
        if ($what -match '^target\.still=([01])$') { $marks.Add([pscustomobject]@{ t = $t; v = $Matches[1] }) }
        elseif ($what -eq 'target.key' -and $rest -match '^ (down|up) vk=(\d+)(?: ago=\d+)?\s*$') { $ks.Add([pscustomobject]@{ t = $t; dir = $Matches[1]; vk = $Matches[2] }) }
        elseif ($what -eq 'target.click') { $clicks.Add([pscustomobject]@{ t = $t }) }
        elseif ($what -eq 'target.text') { $texts.Add([pscustomobject]@{ t = $t }) }
        elseif ($what -eq 'target.focus=0') { $unfocus.Add([pscustomobject]@{ t = $t }) }
    }
    if (-not $ks.Count) { $nv.Add('no_keys'); return @(& $Head) }
    # Back from the last key while the keys come less than 1.5 s apart.
    $j = $ks.Count - 1
    while ($j -gt 0 -and ($ks[$j].t - $ks[$j - 1].t).TotalMilliseconds -lt 1500) { $j-- }
    $k0 = $ks[$j]; $k1 = $ks[$ks.Count - 1]; $kPrev = if ($j -gt 0) { $ks[$j - 1] } else { $null }
    $burst = @($ks | Select-Object -Skip $j)
    $kp = Get-KeyPairs $burst
    if ($kp.upMissing) { $fail.Add('key_up_missing') }
    if ($kp.upOnly) { $fail.Add('key_down_missing') }
    $stats = @($rows | Where-Object { $_.m -match '^stats size=' })
    $sa = @($stats | Where-Object { $_.t -le $k0.t.AddMilliseconds(-200) -and ($null -eq $kPrev -or $_.t -ge $kPrev.t.AddMilliseconds(200)) }) | Select-Object -Last 1
    $sb = @($stats | Where-Object { $_.t -ge $k1.t.AddMilliseconds(200) }) | Select-Object -First 1
    $taken = 'n/a'; $failDelta = 'n/a'; $keysTaken = 'n/a'; $keysFail = 'n/a'; $moves = 'n/a'; $syncs = 'n/a'; $clk = 'n/a'; $focusLost = 'n/a'
    if (-not $sa) { $nv.Add('no_quiet_stats_before_typing') }
    if (-not $sb) { $nv.Add('no_stats_after_typing') }
    if ($sa -and $sb) {
        if (@($rows | Where-Object { $_.i -gt $sa.i -and $_.i -le $sb.i -and $_.m -match '^agent\.identity ' }).Count) { $nv.Add('agent_restarted') }
        # For the record only: input= and input_fail= (every event), the pointer counters.
        $x = & $Num $sb.m 'input'; $y = & $Num $sa.m 'input'; if ($null -ne $x -and $null -ne $y) { $taken = $x - $y }
        $x = & $Num $sb.m 'input_fail'; $y = & $Num $sa.m 'input_fail'; if ($null -ne $x -and $null -ne $y) { $failDelta = $x - $y }
        $x = & $Num $sb.m 'pointer_udp'; $y = & $Num $sa.m 'pointer_udp'; if ($null -ne $x -and $null -ne $y) { $moves = $x - $y }
        $x = & $Num $sb.m 'pointer_sync'; $y = & $Num $sa.m 'pointer_sync'; if ($null -ne $x -and $null -ne $y) { $syncs = $x - $y }
        $clk = @($clicks | Where-Object { $_.t -gt $sa.t -and $_.t -le $sb.t }).Count
        $focusLost = @($unfocus | Where-Object { $_.t -gt $sa.t -and $_.t -le $sb.t }).Count
        # Review of #104 r10 (item 4): the keys Windows took, as the agent counted them; r11 (item
        # 3): the same check as lock-check's (Get-KeyCounters).
        $kn = Get-KeyCounters $sa $sb $nv
        if ($null -ne $kn) {
            $keysTaken = $kn.taken; $keysFail = $kn.fail
            if ($keysFail -gt 0) { $nv.Add('input_refused') }
            elseif ($keysTaken -ne $burst.Count) {
                if ((($syncs -is [int64]) -and $syncs -gt 0) -or $clk -gt 0) { $nv.Add('pointer_or_click_in_window') }
                elseif ($focusLost -gt 0) { $nv.Add('picture_lost_focus') }
                else { $fail.Add('counts_differ') }
            }
        }
    } else {
        # No window (other reasons say why): a stats line that is there still needs the counters.
        $null = Get-KeyCounters $sa $sb $nv
    }
    # Held still: the last target.still line at or before the first key says 1, and no
    # target.still=0 until 200 ms after the last key.
    $to = $k1.t.AddMilliseconds(200)
    $m0 = @($marks | Where-Object { $_.t -le $k0.t }) | Select-Object -Last 1
    $stillAtStart = $null -ne $m0 -and $m0.v -eq '1'
    $held = [int]($stillAtStart -and -not @($marks | Where-Object { $_.t -gt $k0.t -and $_.t -le $to -and $_.v -eq '0' }).Count)
    $anyStill = $stillAtStart -or [bool]@($marks | Where-Object { $_.t -gt $k0.t -and $_.t -le $to -and $_.v -eq '1' }).Count
    $tw = @($texts | Where-Object { $_.t -ge $k0.t -and $_.t -le $to }).Count
    if ($Group -eq 'still') {
        if (-not $held) { $nv.Add('burst_not_held_still') }
        elseif ($tw) { $fail.Add('text_while_still') }
    } elseif ($anyStill) { $nv.Add('picture_held_still') }
    elseif (-not $tw) { $nv.Add('no_text') }
    @(& $Head) + @(
        "h7a.key-count typing_from=$(& $Fmt $k0.t) typing_to=$(& $Fmt $k1.t) stats_before=$(& $Fmt $(if ($sa) { $sa.t })) stats_after=$(& $Fmt $(if ($sb) { $sb.t })) taken=$taken keys_taken=$keysTaken keys_fail=$keysFail input_fail_delta=$failDelta picture_keys=$($burst.Count) downs=$($kp.downs) ups=$($kp.ups) up_missing=$($kp.upMissing) up_only=$($kp.upOnly) held_still=$held text_changes=$tw pointer_moves=$moves pointer_sync=$syncs clicks=$clk focus_lost=$focusLost"
    )
}

# The newest saved copy of a run's log in out (Remove-Run -Save): the test picture's by default.
function Get-SavedLog([string]$Pattern = 'target-*-input-target.log') {
    if (-not (Test-Path -LiteralPath $OutDir)) { return $null }
    Get-ChildItem -LiteralPath $OutDir -Filter $Pattern -File -Force | Sort-Object Name | Select-Object -Last 1
}

function Restore-ViewerAddress([string]$Prefix) {
    if (-not (Test-Path -LiteralPath $SavedAddr)) { Say "$Prefix address=unchanged"; return }
    $t = (Read-Text $SavedAddr).Trim()
    $c = Get-Console
    if (-not $c.User) { Say "$Prefix error=nobody_signed_in address_not_restored"; return }
    $owner = ''; $line = ''
    if ($t -match '^sid=(\S+) (.*)$') { $owner = $Matches[1]; $line = $Matches[2] }
    if ($line -notmatch $SavedRx) { Say "$Prefix error=bad_saved_address"; return }
    if ($owner -ne (Get-Sid $c.User)) { Say "$Prefix error=console_user_changed address_not_restored"; return }
    Say (Invoke-InSession -Inner 'viewer-restore' -Data @{ line = $line })
    Remove-Item -LiteralPath $SavedAddr -Force
}

switch ($Action) {
    'status' {
        # A restart changes boot= and service_pid= (and the agent's pid): Step 3.5 compares them.
        $svc = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
        Say "h7a.status boot='$(Get-BootTime)' service=$(if ($svc) { $svc.State } else { 'none' }) service_pid=$(if ($svc -and $svc.ProcessId) { $svc.ProcessId } else { 'none' })"
        Show-Console 'h7a.status'
        foreach ($s in Get-Sessions) { if ($s.Id -ne 65536) { Say "h7a.status session=$($s.Id) station=$($s.Station) state=$($s.State) user=$(if ($s.User) { $s.User } else { 'none' })" } }
        foreach ($p in Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe' OR Name='Jerislink.exe'") {
            Say "h7a.status process=$($p.Name) pid=$($p.ProcessId) session=$($p.SessionId) path='$($p.ExecutablePath)' args='$(($p.CommandLine -replace '^"[^"]*"\s*|^\S+\s*', ''))'"
        }
        $udp = @(Get-NetUDPEndpoint -LocalPort 38402 -ErrorAction SilentlyContinue)
        Say "h7a.status udp38402_in_use=$([int]($udp.Count -gt 0)) owner_pids=$((@($udp | ForEach-Object OwningProcess) | Sort-Object -Unique) -join ',')"
        Say "h7a.status password_stored=$([int](Test-Path -LiteralPath $SecretFile))"
        Say "h7a.status autologon $(Get-AutologonState)"
        $runs = if (Test-Path -LiteralPath $RunsDir) { @(Get-ChildItem -LiteralPath $RunsDir -Directory -Force | ForEach-Object Name) } else { @() }
        $tasks = @(Get-ScheduledTask -TaskName 'H7aConsole-*' -ErrorAction SilentlyContinue | ForEach-Object { "$($_.TaskName):$($_.State)" })
        Say "h7a.status runs=$($runs -join ',') tasks=$($tasks -join ',')"
    }
    'stage-check' { Say "h7a.stage-check ok dir=$(Split-Path -Parent $Self) items=$script:StageItems" }
    'prepare' {
        $u = Initialize-Root
        Say "h7a.prepare root=$Root console_user=$($u.User) sid=$($u.Sid)"
        foreach ($d in $Root, $OutDir, $SecretDir, $RunsDir, $FilesDir) {
            if (Test-Path -LiteralPath $d) { Say "h7a.prepare acl path=$d $(Get-AclText $d)" }
        }
    }
    'password-store' {
        # Asked here, once, unless the caller passes a SecureString: never a plain-text parameter,
        # so the password is not on a command line, in the history or in a log.
        $pw = $SecurePassword
        if (-not $pw) { $pw = Read-Host -AsSecureString 'Throwaway test password to keep for this test (not shown)' }
        try {
            if (-not $pw -or $pw.Length -lt 1) { throw 'no password given; nothing was stored' }
            [void](Initialize-Root)
            try { Add-Type -AssemblyName System.Security } catch { }  # PowerShell 7 has it already
            # The UTF-8 bytes for DPAPI come from the SecureString's BSTR through a char array, never
            # a .NET string; the BSTR, the chars and the bytes are zeroed as soon as DPAPI has them.
            $n = $pw.Length
            $chars = New-Object char[] $n
            $plain = $null
            $b = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($pw)
            try {
                [Runtime.InteropServices.Marshal]::Copy($b, $chars, 0, $n)
                $plain = [Text.Encoding]::UTF8.GetBytes($chars)
                $prot = [Security.Cryptography.ProtectedData]::Protect($plain, $null, 'LocalMachine')
            } finally {
                [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($b)
                [Array]::Clear($chars, 0, $chars.Length)
                if ($null -ne $plain) { [Array]::Clear($plain, 0, $plain.Length) }
            }
            [IO.File]::WriteAllBytes($SecretFile, $prot)
            Say "h7a.password-store stored=1 chars=$n"
        } finally {
            if ($pw -and -not $SecurePassword) { $pw.Dispose() }
            $pw = $null
        }
    }
    'password-forget' { Remove-Item -LiteralPath $SecretFile -Force -ErrorAction SilentlyContinue; Say "h7a.password-forget stored=$([int](Test-Path -LiteralPath $SecretFile))" }
    'password-set' {
        $e = if ($Exe) { (Resolve-Path -LiteralPath $Exe).Path } else { $HostExe }
        $n = 'password-set-{0}.png' -f (Get-Date -Format 'HHmmss')
        Say (Invoke-InSession -Inner 'password-set' -Data @{ exe = $e } -Highest -Secret -File $n -Timeout 90)
        $file = Join-Path $OutDir $n
        $k = Get-ItemProperty -Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost' -ErrorAction SilentlyContinue
        $set = if ($k -and ($k.PSObject.Properties.Name -contains 'PasswordSet')) { $k.PasswordSet } else { 0 }
        Say "h7a.password-set registry_password_set=$set shot=$(if (Test-Path -LiteralPath $file) { Copy-Result $file $Out } else { 'none' })"
    }
    'shot' {
        $n = 'shot-{0}.png' -f [guid]::NewGuid().ToString('N').Substring(0, 8)
        Say (Invoke-InSession -Inner 'shot' -File $n)
        $file = Join-Path $OutDir $n
        if (Test-Path -LiteralPath $file) { Say "h7a.shot file=$(Copy-Result $file $Out)" }
    }
    'screen-grid' {
        $n = 'grid-{0}.txt' -f [guid]::NewGuid().ToString('N').Substring(0, 8)
        Say (Invoke-InSession -Inner 'screen-grid' -File $n)
        $file = Join-Path $OutDir $n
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
        $u = Initialize-Root
        $n = if ($Name) { $Name } else { 'h7a-test-{0}.txt' -f (Get-Date -Format 'HHmmss') }
        if ($n -match '[\\/:*?"<>|]' -or $n -match '^\.+$') { throw "-Name must be a plain file name" }
        # Initialize-Root made $FilesDir (owner and access list checked, links removed).
        $f = Join-Path $FilesDir $n
        Remove-Tree $f
        [IO.File]::WriteAllText($f, "JerisLink H7a test file $n $(Get-Date -Format s)`r`n")
        Say "h7a.make-file file=$f bytes=$((Get-Item -LiteralPath $f).Length) sha256=$((Get-FileHash -LiteralPath $f -Algorithm SHA256).Hash.ToLower())"
    }
    'run' {
        if (-not $Exe) { throw '-Exe is required' }
        $e = (Resolve-Path -LiteralPath $Exe).Path
        $vd = ''
        if ($ViewerEnv) {
            $vd = Join-Path $RunsDir 'viewer'
            if (-not (Test-Path -LiteralPath (Join-Path $vd 'local'))) { throw '-ViewerEnv needs the viewer started by viewer-start' }
        }
        Say (Invoke-InSession -Inner 'run' -Data @{ exe = $e; args = $Arguments; env = @($Env); viewerDir = $vd; timeoutMs = $TimeoutSec * 1000 } -Highest:$Elevated -Timeout ($TimeoutSec + 15))
    }
    'signout' {
        $c = Get-ConsoleUser
        # The sign-out runs in the user's own session (Microsoft: tsdiscon, tscon and logoff do
        # not support the console session; ExitWindowsEx signs out the calling process's user).
        Say (Invoke-InSession -Inner 'signout' -Timeout 30)
        $deadline = (Get-Date).AddSeconds(120); $now = $null
        do { Start-Sleep -Seconds 2; $now = Get-Console } while ((Get-Date) -lt $deadline -and ($now.User -or -not $now.LogonUi))
        $left = @(Get-Sessions | Where-Object { $_.Id -eq $c.Id -and $_.User }).Count -gt 0
        Say "h7a.signout session=$($c.Id) user=$($c.User) signed_out=$([int](-not $now.User -and $now.LogonUi)) old_session_signed_in=$([int]$left)"
        Show-Console 'h7a.signout now'
    }
    'autologon' {
        if (-not $User) { throw '-User is required' }
        if ($User -match '^([^\\]+)\\([^\\]+)$') { $dom = $Matches[1]; $nm = $Matches[2] } else { $dom = $env:COMPUTERNAME; $nm = $User }
        $sid = Get-Sid "$dom\$nm"
        $f = Get-AutologonFacts
        if ($f.marker -or $f.off_task) { throw "an automatic sign-in armed by this helper is still set up ($(Get-AutologonState)): run autologon-off first" }
        if (Test-AutologonSetUp $f) {
            throw "an automatic sign-in this helper did not arm is set up on this PC (AutoAdminLogon=1, a stored password or an AutoLogonCount: $(Get-AutologonState)); refusing to change it"
        }
        # Asked here, once, unless the caller passes it: in memory only, never printed or on disk.
        $pw = $SecurePassword
        if (-not $pw) { $pw = Read-Host -AsSecureString "Password of $dom\$nm for one automatic sign-in (not shown, not saved)" }
        if (-not $pw -or $pw.Length -lt 1) { throw 'no password given; nothing was changed' }
        Initialize-Lsa
        $b = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($pw)
        $changed = $false; $done = $false
        try {
            $rc = [H7aLsa]::CheckLogon($nm, $dom, $b)
            if ($rc -ne 0) { throw "the test sign-in of $dom\$nm failed (Windows error $rc$(if ($rc -eq 1326) { ': wrong user name or password' })); nothing was changed" }
            $c = Get-Console
            # The time in this start by which the task clears it if the PC has not restarted (whole seconds).
            $until = (Get-Date).AddMinutes($AutoOffMinutes)
            $until = $until.AddTicks(-($until.Ticks % [TimeSpan]::TicksPerSecond))
            $armed = "user=$dom\$nm boot=$(Get-BootStamp) until=$($until.ToString('yyyyMMddHHmmss')) session=$($c.Id) console_user=$($c.User)"
            # The user name shown at the sign-in screen before: put back if this rolls back.
            $wl = Get-ItemProperty -Path $Winlogon; $prev = @{}
            foreach ($n in 'DefaultUserName', 'DefaultDomainName') { $prev[$n] = if (@($wl.PSObject.Properties.Name) -contains $n) { [string]$wl.$n } else { $null } }
            # From here on, any failure (or Ctrl+C) clears it all again in finally.
            $changed = $true
            # 1. The marker: what this helper armed (autologon-off, cleanup and the task read it).
            if (-not (Test-Path -Path $MarkerKey)) { New-Item -Path $MarkerKey -Force | Out-Null }
            Set-ItemProperty -Path $MarkerKey -Name $MarkerName -Value $armed -Type String
            # 2. The task as SYSTEM that clears it: at u's sign-in; 5 minutes after the next start in
            #    case u is not signed in then (wrong password, or the sign-in did not happen); and at
            #    $until in this start, in case the restart is cancelled (shutdown /a) or never made,
            #    then again every $AutoOffRetryMinutes with no end. A start can be lost: with
            #    IgnoreNew, Task Scheduler skips a start while a run of this task is still going (the
            #    sign-in branch waits up to 90 s), and a clear can fail (error=not_cleared, task and
            #    marker kept). The repeat gives a fresh run a minute later in both cases, and stops
            #    only when a run reads it back cleared and removes the task. IgnoreNew stays on
            #    purpose: two runs at once (Parallel) would clear the same secret and task together,
            #    and a run already going clears it itself once until= has passed. StartWhenAvailable
            #    runs a start missed while the PC was off or asleep as soon as it can.
            $a = New-ScheduledTaskAction -Execute $Ps -Argument "-NoProfile -NonInteractive -ExecutionPolicy Bypass -File `"$Self`" autologon-off -AtSignIn"
            $atLogOn = New-ScheduledTaskTrigger -AtLogOn -User "$dom\$nm"
            $atStart = New-ScheduledTaskTrigger -AtStartup
            $atStart.Delay = 'PT5M'
            $atUntil = New-ScheduledTaskTrigger -Once -At $until -RepetitionInterval (New-TimeSpan -Minutes $AutoOffRetryMinutes)
            $p = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
            $s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes 5) `
                -MultipleInstances IgnoreNew -StartWhenAvailable
            Register-ScheduledTask -TaskName $AutoOffTask -Action $a -Trigger @($atLogOn, $atStart, $atUntil) -Principal $p -Settings $s -Description $armed -Force | Out-Null
            $t = Get-ScheduledTask -TaskName $AutoOffTask -ErrorAction SilentlyContinue
            if (-not $t) { throw 'the task that clears it again is not registered' }
            $tt = @($t.Triggers | Where-Object { $_.CimClass.CimClassName -eq 'MSFT_TaskTimeTrigger' })
            $clearBy = @($tt | ForEach-Object { $_.StartBoundary })
            $retry = "PT$($AutoOffRetryMinutes)M"
            if ($clearBy.Count -ne 1 -or @($t.Triggers).Count -ne 3 -or $tt[0].Repetition.Interval -ne $retry -or $tt[0].Repetition.Duration -or
                [string]$t.Settings.MultipleInstances -ne 'IgnoreNew' -or -not $t.Settings.StartWhenAvailable) {
                throw 'the task that clears it again does not read back with its three triggers, the repeat after until= and its settings'
            }
            # 3. Only now the password (LSA secret, not the registry) and the automatic sign-in.
            $rc = [H7aLsa]::StoreBstr('DefaultPassword', $b, $pw.Length)
            if ($rc -ne 0) { throw "storing the password for the automatic sign-in failed (Windows error $rc)" }
            Remove-ItemProperty -Path $Winlogon -Name DefaultPassword -ErrorAction SilentlyContinue
            Set-ItemProperty -Path $Winlogon -Name DefaultUserName -Value $nm -Type String
            Set-ItemProperty -Path $Winlogon -Name DefaultDomainName -Value $dom -Type String
            Set-ItemProperty -Path $Winlogon -Name AutoLogonCount -Value 1 -Type DWord
            Set-ItemProperty -Path $Winlogon -Name AutoAdminLogon -Value '1' -Type String
            $f = Get-AutologonFacts
            if ($f.auto_admin_logon -ne '1' -or $f.lsa_secret -ne 'present' -or $f.default_password -ne 'absent' -or
                $f.autologon_count -ne '1' -or -not $f.off_task -or -not $f.marker) { throw "the automatic sign-in did not read back as armed ($(Get-AutologonState))" }
            Say "h7a.autologon armed $armed sid=$sid password_checked=1 clear_by='$($clearBy[0])' retry_every=$retry"
            Say "h7a.autologon $(Get-AutologonState)"
            if ($Restart) {
                & shutdown.exe /r /t 10 /d p:0:0 /c 'JerisLink H7a test: restart for one automatic sign-in'
                $se = $LASTEXITCODE
                if ($se -ne 0) { throw "the restart did not start (shutdown exit $se)" }
                Say "h7a.autologon restart=1 shutdown_exit=0 in_seconds=10 (if it is cancelled with shutdown /a or does not happen, the task clears it at until= and tries again every minute until cleared; autologon-off clears it now)"
            }
            $done = $true
        } finally {
            [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($b)
            if (-not $SecurePassword) { $pw.Dispose() }
            $pw = $null
            if ($changed -and -not $done) {
                foreach ($n in $prev.Keys) {
                    try {
                        if ($null -eq $prev[$n]) { Remove-ItemProperty -Path $Winlogon -Name $n -ErrorAction SilentlyContinue }
                        else { Set-ItemProperty -Path $Winlogon -Name $n -Value $prev[$n] -Type String }
                    } catch { }
                }
                Say (Undo-Autologon 'h7a.autologon rolled_back=1')
            }
        }
    }
    'autologon-off' {
        $by = [Security.Principal.WindowsIdentity]::GetCurrent().Name
        $record = New-AutologonRecord
        $why = 'asked'
        if ($AtSignIn) {
            # From the task: at a sign-in of the armed user, 5 minutes after a start, or at until=.
            # Only the automatic sign-in it was armed for clears it at once (a sign-in of the same
            # user in the same start, such as a remote shell, does not); a later start without that
            # sign-in clears it too, since Windows used its one try at that start; and so does
            # reaching until= in the same start (the restart was cancelled or never made), checked
            # again while this run waits and before it gives up: a run that is still waiting at
            # until= makes Task Scheduler skip the until= start (IgnoreNew), so it clears it itself.
            $armed = Get-AutologonMarker
            if (-not $armed) { $t = Get-ScheduledTask -TaskName $AutoOffTask -ErrorAction SilentlyContinue; if ($t) { $armed = $t.Description } }
            if (-not $armed) {
                [void](Write-AutologonRecord $record "h7a.autologon-off skipped=not_armed by=$by at=$(Get-Date -Format s)")
                exit 0
            }
            $w = @{}
            foreach ($m in [regex]::Matches($armed, '(\w+)=(\S*)')) { $w[$m.Groups[1].Value] = $m.Groups[2].Value }
            $until = [datetime]::MinValue
            $hasUntil = $w.ContainsKey('until') -and [datetime]::TryParseExact($w['until'], 'yyyyMMddHHmmss',
                [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::None, [ref]$until)
            $pastUntil = { $hasUntil -and (Get-BootStamp) -eq $w['boot'] -and (Get-Date).AddSeconds(5) -ge $until }
            if (& $pastUntil) {
                $why = 'no_restart_by_until'
            } else {
                $deadline = (Get-Date).AddSeconds(90); $ok = $false; $late = $false
                do {
                    $c = Get-Console
                    $ok = $c.User -and $c.User -eq $w['user'] -and
                        ((Get-BootStamp) -ne $w['boot'] -or [string]$c.Id -ne $w['session'] -or $c.User -ne $w['console_user'])
                    if (-not $ok) { $late = & $pastUntil }
                    if (-not $ok -and -not $late) { Start-Sleep -Seconds 3 }
                } while (-not $ok -and -not $late -and (Get-Date) -lt $deadline)
                if ($ok) { $why = 'signed_in' }
                elseif ($late -or (& $pastUntil)) { $why = 'no_restart_by_until' }
                elseif ((Get-BootStamp) -ne $w['boot']) { $why = 'started_without_the_sign_in' }
                else {
                    [void](Write-AutologonRecord $record "h7a.autologon-off skipped=not_the_automatic_sign_in by=$by at=$(Get-Date -Format s)")
                    exit 0
                }
            }
        } elseif (-not (Get-AutologonMarker) -and -not (Get-ScheduledTask -TaskName $AutoOffTask -ErrorAction SilentlyContinue)) {
            # By hand, with neither the marker nor the task: nothing here is this helper's, so nothing is
            # changed (an automatic sign-in or AutoLogonCount from before the test stays as it is).
            # The exit code is the one autologon-check gives: 1 while a password is stored, AutoAdminLogon=1
            # or an AutoLogonCount is there.
            $f = Get-AutologonFacts
            $line = "h7a.autologon-off skipped=not_armed_by_this_helper by=$by at=$(Get-Date -Format s)"
            if (Test-AutologonSetUp $f) { $line += ' autologon_not_from_this_helper=1 (left as it is)' }
            if (-not (Write-AutologonRecord $record $line)) { $line += " error=$(Get-AutologonRecordError)" }
            Say $line
            Say "h7a.autologon-off now $(Get-AutologonState)"
            if (-not (Test-AutologonCleared $f)) { exit 1 }
            exit 0
        }
        $c = Get-Console
        Say (Undo-Autologon "h7a.autologon-off why=$why console_user=$(if ($c.User) { $c.User } else { 'none' }) by=$by at=$(Get-Date -Format s)" $record)
        Say "h7a.autologon-off now $(Get-AutologonState)"
        if (-not (Test-AutologonCleared (Get-AutologonFacts))) { exit 1 }
        exit 0
    }
    'autologon-check' {
        $f = Get-AutologonFacts
        $ok = Test-AutologonCleared $f
        # The task is what tries again: with it gone (removed by hand, say) and the marker left,
        # nothing clears it on its own any more; autologon-off and cleanup still do, from the marker.
        $note = if (-not $ok -and $f.marker -and -not $f.off_task) { " no_task_to_retry=1 (run autologon-off)" } else { "" }
        Say "h7a.autologon-check cleared=$([int]$ok) $(Get-AutologonState)$note"
        if (-not $ok) { exit 1 }
        exit 0
    }
    'input-target' {
        $t = Invoke-InSession -Inner 'input-target' -Data @{ seconds = $Seconds; moving = [bool]$Moving } -Wait $false -Name 'target' -Marker 'input-target.keep' -Minutes ([math]::Ceiling($Seconds / 60) + 2)
        $log = Join-Path $t.Run 'input-target.log'
        $deadline = (Get-Date).AddSeconds(20); $ready = $null
        while ((Get-Date) -lt $deadline -and -not $ready) {
            Start-Sleep -Milliseconds 500
            $g = Get-RunFile $log
            if ($g) { $ready = Get-Content -LiteralPath $g.FullName | Where-Object { $_ -match 'target\.ready' } | Select-Object -First 1 }
        }
        if (-not $ready) { Remove-Run 'target' -Save }
        Say "h7a.input-target ready=$([int][bool]$ready) $ready"
    }
    'input-log' {
        $g = Get-RunFile (Join-Path $RunsDir 'target\input-target.log')
        if (-not $g) { $g = Get-SavedLog }
        if (-not $g) { Say 'h7a.input-log error=no_log'; break }
        Get-Content -LiteralPath $g.FullName | ForEach-Object { Say "h7a.input-log $_" }
    }
    'received' {
        if (-not $Name) { throw '-Name is required' }
        Say (Invoke-InSession -Inner 'received' -Data @{ name = $Name; delete = [bool]$Delete })
    }
    'input-target-stop' {
        $run = Join-Path $RunsDir 'target'
        $ri = Get-Item -LiteralPath $run -Force -ErrorAction SilentlyContinue
        if ($ri) {
            if (-not (Test-Link $ri)) { Remove-Item -LiteralPath (Join-Path $run 'input-target.keep') -Force -ErrorAction SilentlyContinue }
            $deadline = (Get-Date).AddSeconds(10)
            while ((Get-Date) -lt $deadline) {
                $g = Get-RunFile (Join-Path $run 'input-target.log')
                if ($g -and (Select-String -LiteralPath $g.FullName -Pattern 'target\.end' -Quiet)) { break }
                Start-Sleep -Milliseconds 500
            }
            [void](Wait-TaskStopped 'H7aConsole-target' 10)
            Remove-Run 'target' -Save
        }
        $g = Get-SavedLog
        if (-not $g) { Say 'h7a.input-target-stop error=no_log'; break }
        Get-Content -LiteralPath $g.FullName | ForEach-Object { Say "h7a.input-target-stop $_" }
        Say "h7a.input-target-stop file=$($g.FullName)"
    }
    'uac' {
        $t = Invoke-InSession -Inner 'uac' -Wait $false -Name 'uac' -Minutes 30
        $deadline = (Get-Date).AddSeconds(20); $c = $null
        do { Start-Sleep -Milliseconds 500; $c = Get-Console } while ((Get-Date) -lt $deadline -and -not $c.Consent)
        Start-Sleep -Seconds 2
        Say "h7a.uac prompt_open=$([int]$c.Consent)"
        if (-not $c.Consent) {
            [void](Wait-TaskStopped $t.Task 10)
            $r = Get-RunFile $t.Result
            if ($r) { Say (Read-Text $r.FullName).TrimEnd() }
            Remove-Run 'uac' -Save
        }
        Say (Get-Gate)
    }
    'uac-dismiss' {
        $c = Get-Console
        foreach ($p in @(Get-Process -Name consent -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $c.Id })) { Stop-Process -Id $p.Id -Force }
        $run = Join-Path $RunsDir 'uac'
        $rf = Join-Path $run 'result.txt'
        $deadline = (Get-Date).AddSeconds(20)
        while ((Get-Date) -lt $deadline -and (Test-Path -LiteralPath $run) -and -not (Get-RunFile $rf)) { Start-Sleep -Milliseconds 500 }
        Start-Sleep -Seconds 2
        $c = Get-Console
        Say "h7a.uac-dismiss prompt_open=$([int]$c.Consent) marker=$([int](Test-Path -LiteralPath (Join-Path $run 'uac-marker.txt')))"
        $r = Get-RunFile $rf
        if ($r) { Say (Read-Text $r.FullName).TrimEnd() }
        [void](Wait-TaskStopped 'H7aConsole-uac' 10)
        Remove-Run 'uac' -Save
        Say (Get-Gate)
    }
    'lock' {
        # The marker for lock-check: the lines both logs have before the call.
        $hn = if (Test-Path -LiteralPath $HostLog) { @(Get-Content -LiteralPath $HostLog).Count } else { -1 }
        $sn = if (Test-Path -LiteralPath $SvcLog) { @(Get-Content -LiteralPath $SvcLog).Count } else { -1 }
        Say "h7a.lock marker host_log_lines=$hn service_log_lines=$sn"
        # The test picture (input-target) stands still from about 0.5 s before the call until
        # 3 s after it (Set-PictureStill, Clear-PictureStill).
        # -Moving (Step 4.7R, group moving): the picture is not held still.
        $still = 0
        if (-not $Moving) { $still = Set-PictureStill; if ($still) { Start-Sleep -Milliseconds 500 } }
        Say "h7a.lock picture_still=$still group=$(if ($Moving) { 'moving' } else { 'still' })"
        # With the test picture running it makes the call (Request-PictureLock); else, or with
        # -ViaTask, a task in the session does.
        $r = if ($ViaTask) { $null } else { Request-PictureLock }
        if ($null -eq $r) { $r = Invoke-InSession -Inner 'lock' }
        Say $r
        Start-Sleep -Seconds 3
        if ($still) { [void](Clear-PictureStill) }
        Show-Console 'h7a.lock now'
        Say (Get-Gate)
    }
    'tone' { Say (Invoke-InSession -Inner 'tone' -Data @{ seconds = [math]::Min($Seconds, 30) } -Timeout 60) }
    'gate' { Say (Get-Gate) }
    'lock-check' {
        if (-not (Test-Path -LiteralPath $HostLog)) { Say 'h7a.lock-check error=no_host_log'; break }
        $hl = @(Get-Content -LiteralPath $HostLog)
        $sl = if (Test-Path -LiteralPath $SvcLog) { @(Get-Content -LiteralPath $SvcLog) } else { @() }
        $g = Get-RunFile (Join-Path $RunsDir 'target\input-target.log')
        if (-not $g) { $g = Get-SavedLog }
        $tl = if ($g) { @(Get-Content -LiteralPath $g.FullName) } else { @() }
        $group = if ($Moving) { 'moving' } else { 'still' }
        foreach ($l in @(Measure-LockRun $hl $sl $HostLogLines $ServiceLogLines $LockCalledAt $tl $group)) { Say $l }
    }
    'still-on' {
        $still = Set-PictureStill
        if ($still) { Start-Sleep -Milliseconds 500 }
        Say "h7a.still-on picture_still=$still"
    }
    'still-off' { Say "h7a.still-off removed=$(Clear-PictureStill)" }
    'key-count' {
        if (-not (Test-Path -LiteralPath $HostLog)) { Say 'h7a.key-count error=no_host_log'; break }
        $hl = @(Get-Content -LiteralPath $HostLog)
        $g = Get-RunFile (Join-Path $RunsDir 'target\input-target.log')
        if (-not $g) { $g = Get-SavedLog }
        $tl = if ($g) { @(Get-Content -LiteralPath $g.FullName) } else { @() }
        $group = if ($Moving) { 'moving' } else { 'still' }
        foreach ($l in @(Measure-KeyCount $hl $tl $group)) { Say $l }
    }
    'viewer-start' {
        if (-not $HostIp) { throw '-HostIp is required' }
        $e = Get-StagedViewer
        if (Get-ViewerProcs $e) { throw "a viewer from $e is already running (viewer-stop first)" }
        $udp = @(Get-NetUDPEndpoint -LocalPort 38402 -ErrorAction SilentlyContinue)
        if ($udp.Count) {
            $owners = @($udp | ForEach-Object { $p = Get-Process -Id $_.OwningProcess -ErrorAction SilentlyContinue; "$($_.OwningProcess):$(if ($p) { $p.ProcessName } else { '?' })" }) -join ','
            throw "UDP port 38402 is in use on this PC ($owners): another JerisLink viewer is connected here. Wait until it is free; do not stop it."
        }
        $save = -not (Test-Path -LiteralPath $SavedAddr)
        # The task stays running with the viewer (up to 4 hours); viewer-stop ends both.
        Say (Invoke-InSession -Inner 'viewer-start' -Data @{ exe = $e; hostIp = $HostIp; save = $save } -Name 'viewer' -Minutes 240 -Keep -Timeout 45)
        if ($save) {
            $g = Get-RunFile (Join-Path $RunsDir 'viewer\saved-address.txt')
            $ownerFile = Join-Path $RunsDir 'viewer.owner'
            if ($g -and (Test-Path -LiteralPath $ownerFile)) {
                $line = (Read-Text $g.FullName).Trim()
                if ($line -match $SavedRx) {
                    [IO.File]::WriteAllText($SavedAddr, "sid=$((Read-Text $ownerFile).Trim()) $line")
                    Say 'h7a.viewer-start address_saved=1'
                } else { Say 'h7a.viewer-start error=bad_saved_address' }
                Remove-Item -LiteralPath $g.FullName -Force
            }
        }
    }
    'viewer-connect' {
        if (-not $HostIp) { throw '-HostIp is required' }
        Say (Invoke-InSession -Inner 'viewer-connect' -Data @{ exe = (Get-StagedViewer); hostIp = $HostIp } -Secret -Timeout 120)
    }
    'viewer-state' { Say (Invoke-InSession -Inner 'viewer-state' -Data @{ exe = (Get-StagedViewer) }) }
    'viewer-shot' {
        $n = 'viewer-{0}.png' -f [guid]::NewGuid().ToString('N').Substring(0, 8)
        Say (Invoke-InSession -Inner 'viewer-shot' -Data @{ exe = (Get-StagedViewer) } -File $n)
        $file = Join-Path $OutDir $n
        if (Test-Path -LiteralPath $file) { Say "h7a.viewer-shot file=$(Copy-Result $file $Out)" }
    }
    'viewer-grid' {
        $n = 'vgrid-{0}.txt' -f [guid]::NewGuid().ToString('N').Substring(0, 8)
        Say (Invoke-InSession -Inner 'viewer-grid' -Data @{ exe = (Get-StagedViewer); sw = $SourceWidth; sh = $SourceHeight } -File $n)
        $file = Join-Path $OutDir $n
        if (Test-Path -LiteralPath $file) { Say "h7a.grid $(Read-Text $file)"; Say "h7a.viewer-grid file=$(Copy-Result $file $Out)" }
    }
    'viewer-input' {
        Say (Invoke-InSession -Inner 'viewer-input' -Data @{ exe = (Get-StagedViewer); click = [bool]$Click; text = [string]$Text; keys = @($Keys) })
    }
    'viewer-stream' {
        $sec = [math]::Max(5, [math]::Min($Seconds, 120))
        $t = Invoke-InSession -Inner 'viewer-stream' -Data @{ exe = (Get-StagedViewer); seconds = $sec; delayMs = 2000 } -Wait $false -Name 'stream' -Marker 'viewer-stream.keep' -Minutes ([math]::Ceiling($sec / 60) + 2)
        $log = Join-Path $t.Run 'viewer-stream.log'
        $deadline = (Get-Date).AddSeconds(20); $ready = $null
        while ((Get-Date) -lt $deadline -and -not $ready) {
            Start-Sleep -Milliseconds 300
            $g = Get-RunFile $log
            if ($g) { $ready = Get-Content -LiteralPath $g.FullName | Where-Object { $_ -match 'stream\.ready' } | Select-Object -First 1 }
        }
        if (-not $ready) { Remove-Run 'stream' -Save }
        Say "h7a.viewer-stream ready=$([int][bool]$ready) $ready"
    }
    'viewer-stream-stop' {
        $run = Join-Path $RunsDir 'stream'
        $ri = Get-Item -LiteralPath $run -Force -ErrorAction SilentlyContinue
        if ($ri) {
            if (-not (Test-Link $ri)) { Remove-Item -LiteralPath (Join-Path $run 'viewer-stream.keep') -Force -ErrorAction SilentlyContinue }
            $deadline = (Get-Date).AddSeconds(10)
            while ((Get-Date) -lt $deadline) {
                $g = Get-RunFile (Join-Path $run 'viewer-stream.log')
                if ($g -and (Select-String -LiteralPath $g.FullName -Pattern 'stream\.end' -Quiet)) { break }
                Start-Sleep -Milliseconds 300
            }
            [void](Wait-TaskStopped 'H7aConsole-stream' 10)
            Remove-Run 'stream' -Save
        }
        $g = Get-SavedLog 'stream-*-viewer-stream.log'
        if (-not $g) { Say 'h7a.viewer-stream-stop error=no_log'; break }
        $ls = @(Get-Content -LiteralPath $g.FullName)
        $k = @($ls | Where-Object { $_ -match ' stream\.key ' })
        foreach ($l in @($ls | Where-Object { $_ -notmatch ' stream\.key ' })) { Say "h7a.viewer-stream-stop $l" }
        $first = if ($k.Count) { $k[0].Substring(0, 12) } else { 'none' }
        $last = if ($k.Count) { $k[-1].Substring(0, 12) } else { 'none' }
        Say "h7a.viewer-stream-stop key_lines=$($k.Count) first_key=$first last_key=$last file=$($g.FullName)"
    }
    'viewer-stop' {
        $e = Get-StagedViewer
        foreach ($p in Get-ViewerProcs $e) { Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue; Say "h7a.viewer-stop stopped pid=$($p.ProcessId)" }
        Start-Sleep -Seconds 1
        Remove-Run 'viewer'
        Restore-ViewerAddress 'h7a.viewer-stop'
    }
    'cleanup' {
        # Only an automatic sign-in this helper armed (its task or marker is left) is cleared.
        if ((Get-AutologonMarker) -or (Get-ScheduledTask -TaskName $AutoOffTask -ErrorAction SilentlyContinue)) {
            Say (Undo-Autologon 'h7a.cleanup autologon')
        } else {
            if (Test-AutologonSetUp (Get-AutologonFacts)) { Say 'h7a.cleanup autologon_not_from_this_helper=1 (left as it is)' }
        }
        $v = Join-Path (Split-Path -Parent $Self) 'Jerislink.exe'
        if (Test-Path -LiteralPath $v) {
            foreach ($p in Get-ViewerProcs $v) { Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue; Say "h7a.cleanup stopped_viewer=$($p.ProcessId)" }
        }
        # The helper's own folder is in %ProgramData% too, where every user may make folders:
        # nothing in it is removed unless it passes Get-ManagedDirProblem (made by this helper,
        # nobody else may change it). A link, a file or another folder of that name is left as it
        # is, and so is everything in it.
        $rootBad = if (Get-Item -LiteralPath $Root -Force -ErrorAction SilentlyContinue) { Remove-ManagedDir $Root -CheckOnly } else { '' }
        if ($rootBad) { Say "h7a.cleanup root_left=1 error='$rootBad' (nothing in it was removed: record it, then delete it by hand)" }
        else {
            Remove-Run 'viewer'
            if (Test-Path -LiteralPath $SavedAddr) { try { Restore-ViewerAddress 'h7a.cleanup' } catch { Say "h7a.cleanup error='$($_.Exception.Message)' address_not_restored" } }
        }
        # Not the automatic sign-in task: it is removed above, and only once that is cleared.
        foreach ($t in @(Get-ScheduledTask -TaskName 'H7aConsole-*' -ErrorAction SilentlyContinue | Where-Object { $_.TaskName -ne $AutoOffTask })) { Remove-Task $t.TaskName; Say "h7a.cleanup removed_task=$($t.TaskName)" }
        # (Join-Path $Root 'files'): make-file's folder in earlier versions of this helper.
        if (-not $rootBad) { foreach ($d in $RunsDir, (Join-Path $Root 'files'), $SecretFile) { Remove-Tree $d } }
        # make-file's folder: removed only when this helper made it and nobody else may change it;
        # anything else of that name (a link, a file, another folder) is left as it is.
        $filesBad = Remove-ManagedDir $FilesDir
        if ($filesBad) { Say "h7a.cleanup files_left=1 error='$filesBad' (left as it is: record it, then delete it by hand)" }
        if ($All -and -not $rootBad) {
            # Checked above; Remove-Tree never follows a link inside it.
            Remove-Tree $Root
        }
        Say "h7a.cleanup password_stored=$([int](Test-Path -LiteralPath $SecretFile)) runs=$([int](Test-Path -LiteralPath $RunsDir)) root=$([int](Test-Path -LiteralPath $Root)) files=$([int](Test-Path -LiteralPath $FilesDir))"
        Say "h7a.cleanup autologon $(Get-AutologonState)"
        # Not cleared while its task or marker is left (Undo-Autologon keeps both until it reads back
        # cleared): exit 1, and this script's folder must stay, since the task runs this script.
        $f = Get-AutologonFacts
        if ($f.off_task -or $f.marker) {
            Say 'h7a.cleanup armed_autologon_left=1 error=not_cleared (stop: keep this script''s folder, its task runs it; run autologon-off, then cleanup again)'
            exit 1
        }
        Say 'h7a.cleanup armed_autologon_left=0'
        exit 0
    }
}
