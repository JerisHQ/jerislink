<#
.SYNOPSIS
  H8: what the JerisLink Host installer (JerisLinkHost.iss) does to Windows
  besides copying files. Setup and Uninstall run it; it is not meant to be
  run by hand.

.DESCRIPTION
  -Prepare (before Setup writes any file): JerisLinkHost.exe from Setup
  itself (-CheckExe) checks the install folder with --check-service-folder
  (the folder and every folder above it: no link, changeable only by
  SYSTEM, Administrators and TrustedInstaller; the folder, or the one it
  is to be made in, passes nobody else a write right by inheritance).
  Then the folder is made, when it is not there, already locked down
  (owned by Administrators, only SYSTEM and Administrators may write,
  Users read and run, nothing inherited), locked down when it is, and
  checked again. Then a running JerisLinkHost service is stopped, so its
  exe can be replaced. A refusal stops Setup with nothing installed.
  With -Backup <folder> (Setup's locked-down run folder), what is there
  before Setup changes it is recorded there first, once, before any owner
  or ACL is changed: the files Setup keeps in the folder (each with its
  SHA-256), the Start menu shortcut, the Apps entry and the service's
  state. When someone other than SYSTEM, Administrators and TrustedInstaller
  owns or may change one of those files (they are run as an administrator
  by Uninstall or by the service), Setup stops before anything is changed
  or recorded (exit code 7): the file, its owner and ACL, the service and
  the Apps entry stay as they were.

  -Restore -Backup <folder> (Setup did not finish and rolled back what it
  did): what -Prepare recorded there is put back: those files (each copy
  checked against its SHA-256 first), the shortcut, every value of the
  Apps entry, and the service started again when it was running. Setup
  keeps the folder when this fails, and logs the command that runs it
  again; it runs this only once the run folder's copy of this script and
  JerisLinkHost.exe hash to what Setup was built with, and when they do
  not, it keeps the folder too but says not to run them.

  -Install (after Setup copied the files; Setup runs it from its own
  temporary folder, not from the install folder):
    - the folder checked and locked down again; the files Setup put there
      (and no other) get only what they inherit from it, each refused
      when it is a link or a hard link;
    - --check-service-path on the installed exe (the service's own start
      check), before the service is registered;
    - the JerisLinkHost service: LocalSystem, the start type it had (else
      automatic), restart on failure, the JerisLinkHost event source;
    - firewall rules JerisLinkHost-TCP-In (TCP 38400) and
      JerisLinkHost-UDP-In (UDP 38412): inbound, this exe only, from
      100.64.0.0/10 and fd7a:115c:a1e0::/48 only, all profiles;
    - -SasPolicy: SoftwareSASGeneration gets the Services bit (1); the value
      before is recorded under HKLM\SOFTWARE\Jeris\JerisLinkHost\Setup: on
      the first install, and again on an upgrade when someone changed it
      since this installer set it. Without -SasPolicy a value this
      installer set earlier is put back;
    - the service is started (unless -NoStart or it is disabled).

  -Uninstall (before Uninstall deletes the files; when it fails, Uninstall
  stops there and deletes nothing):
    - every user's Send to > JerisLink shortcut that points at this exe
      (one that cannot be checked is kept; one checked as this exe's that
      cannot be deleted fails -Uninstall, once the others are tried);
    - the two firewall rules, each when it is for this folder's exe;
    - when this folder's install is the one in use (the JerisLinkHost
      service runs this folder's exe; with no service, Setup's uninstall
      entry names no other folder), and only then:
      - the JerisLinkHost service and the event source;
      - SoftwareSASGeneration back to what it was, if nobody changed it
        since;
      - unless -KeepSettings: HKLM\SOFTWARE\Jeris\JerisLinkHost (settings,
        password, recent failures), HKLM\SOFTWARE\Jeris when then empty,
        and HKLM\SOFTWARE\JerisLinkHost (the file ledger key).
    Another install's (Setup run again into another folder) stay.
  Files the host received for a user (Downloads\JerisLink) and its staging
  folder (%LOCALAPPDATA%\JerisLinkHost) are the user's and stay.

  Prints what it did. A failure prints "error: <why>" and exits 1.
#>
[CmdletBinding()]
param(
    [Parameter(ParameterSetName = 'Prepare', Mandatory = $true)][switch]$Prepare,
    [Parameter(ParameterSetName = 'Install', Mandatory = $true)][switch]$Install,
    [Parameter(ParameterSetName = 'Uninstall', Mandatory = $true)][switch]$Uninstall,
    [Parameter(ParameterSetName = 'Restore', Mandatory = $true)][switch]$Restore,
    [Parameter(Mandatory = $true)][string]$Folder,
    [Parameter(ParameterSetName = 'Prepare', Mandatory = $true)]
    [Parameter(ParameterSetName = 'Install', Mandatory = $true)]
    [Parameter(ParameterSetName = 'Restore', Mandatory = $true)][string]$CheckExe,
    [Parameter(ParameterSetName = 'Prepare')]
    [Parameter(ParameterSetName = 'Restore', Mandatory = $true)][string]$Backup,
    [Parameter(ParameterSetName = 'Install')][switch]$SasPolicy,
    [Parameter(ParameterSetName = 'Install')][switch]$NoStart,
    [Parameter(ParameterSetName = 'Uninstall')][switch]$KeepSettings
)

# Review of #107 (round 2, item 1): the modules this script loads (they load
# on first use) come from Windows' own folder only, not from a folder of this
# user's (Documents\WindowsPowerShell\Modules) that the same user's programs
# may change without elevation.
$env:PSModulePath = [IO.Path]::Combine([Environment]::GetFolderPath('System'), 'WindowsPowerShell\v1.0\Modules')

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$Name = 'JerisLinkHost'
$ExeName = 'JerisLinkHost.exe'
$EventSourceKey = "HKLM:\SYSTEM\CurrentControlSet\Services\EventLog\Application\$Name"
$SettingsKey = 'HKLM:\SOFTWARE\Jeris\JerisLinkHost'
$VendorKey = 'HKLM:\SOFTWARE\Jeris'
$LedgerKey = 'HKLM:\SOFTWARE\JerisLinkHost'
$SetupKey = "$SettingsKey\Setup"
# Setup's uninstall entry (JerisLinkHost.iss AppId): the folder it last
# installed into.
$UninstallKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{E3002435-4E12-4829-8BBA-7EF7A77FF3E3}_is1'
$UninstallSubKey = 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{E3002435-4E12-4829-8BBA-7EF7A77FF3E3}_is1'
# [Icons] in JerisLinkHost.iss ({autoprograms}, installed for all users).
$ShortcutPath = [IO.Path]::Combine([Environment]::GetFolderPath('CommonPrograms'), 'JerisLink Host Settings.lnk')
$PolicyKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System'
$SasValue = 'SoftwareSASGeneration'
$SasServices = 1
$TailnetRemote = @('100.64.0.0/10', 'fd7a:115c:a1e0::/48')
$FirewallRules = @(
    @{ Name = 'JerisLinkHost-TCP-In'; DisplayName = 'JerisLink Host (TCP-In)'; Protocol = 'TCP'; Port = '38400' },
    @{ Name = 'JerisLinkHost-UDP-In'; DisplayName = 'JerisLink Host (UDP-In)'; Protocol = 'UDP'; Port = '38412' }
)

# What Setup puts in the folder ([Files] in JerisLinkHost.iss), besides
# its own unins###.exe / .dat / .msg. Review of #107 (round 5, item 3): and
# the uninstall helper the Apps entry runs.
$ManagedFiles = @($ExeName, 'host-setup.ps1', 'USAGE.md', 'COPYING-opus.txt', 'JerisLinkHostUninstall.exe')

# Review of #107 (items 2 and 4): a file opened by its name without
# following a link at that name, and looked at through that handle: a
# link, a folder, a file with more than one name (a hard link), or one
# that is somewhere else than its name says (a link on the way). A
# shortcut is read and deleted through that same handle.
$NativeSource = @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace JerisLinkSetup
{
    [ComImport, Guid("000214F9-0000-0000-C000-000000000046"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IShellLinkW
    {
        [PreserveSig]
        int GetPath([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder file, int length, IntPtr findData, uint flags);
    }

    [ComImport, Guid("00000109-0000-0000-C000-000000000046"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IPersistStream
    {
        [PreserveSig] int GetClassID(out Guid id);
        [PreserveSig] int IsDirty();
        [PreserveSig] int Load(IStream stream);
        [PreserveSig] int Save(IStream stream, int clearDirty);
        [PreserveSig] int GetSizeMax(out long size);
    }

    public sealed class PlainFile : IDisposable
    {
        const uint FILE_READ_ATTRIBUTES = 0x80;
        const uint GENERIC_READ = 0x80000000;
        const uint DELETE = 0x10000;
        const uint FILE_SHARE_READ = 1;
        const uint FILE_SHARE_ALL = 7;
        const int FILE_DISPOSITION_INFO = 4;
        const uint OPEN_EXISTING = 3;
        const uint FILE_FLAG_BACKUP_SEMANTICS = 0x02000000;
        const uint FILE_FLAG_OPEN_REPARSE_POINT = 0x00200000;
        const uint FILE_ATTRIBUTE_DIRECTORY = 0x10;
        const uint FILE_ATTRIBUTE_REPARSE_POINT = 0x400;

        [StructLayout(LayoutKind.Sequential)]
        struct FileInfo
        {
            public uint Attributes;
            public uint CreationLow, CreationHigh, AccessLow, AccessHigh, WriteLow, WriteHigh;
            public uint VolumeSerial, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
        }

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security,
            uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool GetFileInformationByHandle(SafeFileHandle file, out FileInfo info);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern uint GetFinalPathNameByHandleW(SafeFileHandle file, StringBuilder path, uint length, uint flags);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool ReadFile(SafeFileHandle file, byte[] buffer, uint length, out uint read, IntPtr overlapped);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool SetFileInformationByHandle(SafeFileHandle file, int infoClass, byte[] info, uint length);
        [DllImport("shlwapi.dll")]
        static extern IStream SHCreateMemStream(byte[] init, uint length);
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool SetKernelObjectSecurity(SafeFileHandle file, uint info, byte[] security);
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool GetKernelObjectSecurity(SafeFileHandle file, uint info, byte[] security, uint length, out uint needed);

        const uint READ_CONTROL = 0x20000;
        const uint WRITE_DAC = 0x40000;
        const uint WRITE_OWNER = 0x80000;
        const uint OWNER_SECURITY_INFORMATION = 1;
        const uint DACL_SECURITY_INFORMATION = 4;
        const uint PROTECTED_DACL_SECURITY_INFORMATION = 0x80000000;

        readonly SafeFileHandle handle;

        // The full path it was opened by.
        public string FullName { get; private set; }
        // null: a plain file with one name, where its name says; else what it is.
        public string Problem { get; private set; }

        PlainFile(SafeFileHandle file, string fullName)
        {
            handle = file;
            FullName = fullName;
            FileInfo info;
            if (!GetFileInformationByHandle(handle, out info)) throw new Win32Exception(Marshal.GetLastWin32Error());
            if ((info.Attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) Problem = "a link (reparse point)";
            else if ((info.Attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) Problem = "a folder";
            else if (info.Links != 1) Problem = "a hard link (" + info.Links + " names)";
            else
            {
                string at = FinalPath(handle);
                if (!string.Equals(at, fullName, StringComparison.OrdinalIgnoreCase))
                    Problem = "it is at " + at + " (a link on the way)";
            }
        }

        static string FinalPath(SafeFileHandle file)
        {
            StringBuilder b = new StringBuilder(1024);
            uint n = GetFinalPathNameByHandleW(file, b, (uint)b.Capacity, 0);
            if (n >= b.Capacity)
            {
                b = new StringBuilder((int)n + 1);
                n = GetFinalPathNameByHandleW(file, b, (uint)b.Capacity, 0);
            }
            if (n == 0 || n >= b.Capacity) throw new Win32Exception(Marshal.GetLastWin32Error());
            string s = b.ToString();
            if (s.StartsWith(@"\\?\UNC\", StringComparison.Ordinal)) return @"\\" + s.Substring(8);
            if (s.StartsWith(@"\\?\", StringComparison.Ordinal)) return s.Substring(4);
            return s;
        }

        // null when nothing is at the path.
        public static PlainFile Open(string path, uint access, uint share)
        {
            string full = System.IO.Path.GetFullPath(path);
            SafeFileHandle file = CreateFileW(full, access, share, IntPtr.Zero, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, IntPtr.Zero);
            if (file.IsInvalid)
            {
                int e = Marshal.GetLastWin32Error();
                if (e == 2 || e == 3) return null;
                throw new Win32Exception(e);
            }
            try
            {
                return new PlainFile(file, full);
            }
            catch
            {
                file.Dispose();
                throw;
            }
        }

        // null: a plain file with one name, where its name says; "" when
        // nothing is there; else what it is.
        public static string Check(string path)
        {
            PlainFile f = Open(path, FILE_READ_ATTRIBUTES, FILE_SHARE_ALL);
            if (f == null) return "";
            using (f) return f.Problem;
        }

        // Review of #107 (round 2, item 1): the folder at path (refused when
        // it is a link, not a folder, or not where its name says) given the
        // owner and DACL in security through one handle, and what it has
        // then, read back through that handle. Set on the handle, the new
        // DACL is not passed on to what is already in the folder (a hard
        // link there is a file somewhere else too).
        public static byte[] LockFolder(string path, byte[] security)
        {
            string full = System.IO.Path.GetFullPath(path);
            using (SafeFileHandle dir = CreateFileW(full, READ_CONTROL | WRITE_DAC | WRITE_OWNER | FILE_READ_ATTRIBUTES,
                FILE_SHARE_ALL, IntPtr.Zero, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, IntPtr.Zero))
            {
                if (dir.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error());
                FileInfo info;
                if (!GetFileInformationByHandle(dir, out info)) throw new Win32Exception(Marshal.GetLastWin32Error());
                if ((info.Attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) throw new InvalidOperationException(full + " is a link (reparse point)");
                if ((info.Attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) throw new InvalidOperationException(full + " is not a folder");
                string at = FinalPath(dir);
                if (!string.Equals(at, full, StringComparison.OrdinalIgnoreCase))
                    throw new InvalidOperationException(full + " is at " + at + " (a link on the way)");
                if (!SetKernelObjectSecurity(dir, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, security))
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                uint need;
                GetKernelObjectSecurity(dir, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, null, 0, out need);
                if (need == 0) throw new Win32Exception(Marshal.GetLastWin32Error());
                byte[] got = new byte[need];
                if (!GetKernelObjectSecurity(dir, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, got, need, out need))
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                return got;
            }
        }

        // To read and then maybe delete: nobody else may write or delete it
        // while it is open. null when nothing is at the path.
        public static PlainFile OpenToDelete(string path)
        {
            return Open(path, GENERIC_READ | DELETE, FILE_SHARE_READ);
        }

        // Review of #107 (round 3, item 1): to look at who may change it.
        // Opened to read, so nobody else may write to it or delete it while
        // it is open, and one open for that now makes this fail (a sharing
        // violation, 32). null when nothing is at the path.
        public static PlainFile OpenToCheck(string path)
        {
            return Open(path, GENERIC_READ, FILE_SHARE_READ);
        }

        // Its owner and DACL, read through this handle.
        public byte[] Security()
        {
            uint need;
            GetKernelObjectSecurity(handle, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, null, 0, out need);
            if (need == 0) throw new Win32Exception(Marshal.GetLastWin32Error());
            byte[] got = new byte[need];
            if (!GetKernelObjectSecurity(handle, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, got, need, out need))
                throw new Win32Exception(Marshal.GetLastWin32Error());
            return got;
        }

        public byte[] Read(int max)
        {
            System.IO.MemoryStream m = new System.IO.MemoryStream();
            byte[] chunk = new byte[65536];
            while (true)
            {
                uint got;
                if (!ReadFile(handle, chunk, (uint)chunk.Length, out got, IntPtr.Zero))
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                if (got == 0) return m.ToArray();
                m.Write(chunk, 0, (int)got);
                if (m.Length > max) throw new System.IO.InvalidDataException("larger than " + max + " bytes");
            }
        }

        // Deleted when this handle is closed.
        public void Delete()
        {
            if (!SetFileInformationByHandle(handle, FILE_DISPOSITION_INFO, new byte[] { 1 }, 1))
                throw new Win32Exception(Marshal.GetLastWin32Error());
        }

        // The path a shortcut (.lnk bytes) points at, "" when none: read by
        // the shell's ShellLink from memory, not resolved.
        public static string LinkTarget(byte[] lnk)
        {
            object link = Activator.CreateInstance(Type.GetTypeFromCLSID(new Guid("00021401-0000-0000-C000-000000000046")));
            try
            {
                IStream stream = SHCreateMemStream(lnk, (uint)lnk.Length);
                if (stream == null) throw new OutOfMemoryException("SHCreateMemStream");
                try
                {
                    int hr = ((IPersistStream)link).Load(stream);
                    if (hr < 0) Marshal.ThrowExceptionForHR(hr);
                }
                finally
                {
                    Marshal.ReleaseComObject(stream);
                }
                StringBuilder path = new StringBuilder(32768);
                int got = ((IShellLinkW)link).GetPath(path, path.Capacity, IntPtr.Zero, 0);
                if (got < 0) Marshal.ThrowExceptionForHR(got);
                return got == 0 ? path.ToString() : "";
            }
            finally
            {
                Marshal.ReleaseComObject(link);
            }
        }

        public void Dispose()
        {
            handle.Dispose();
        }
    }
}
'@

# Straight to stdout (Setup logs it), never into a function's return value.
function Say([string]$Text) { [Console]::Out.WriteLine($Text) }

function Assert-Admin {
    $p = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
    if (-not $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'needs administrator rights'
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

function Get-HostService { Get-CimInstance -ClassName Win32_Service -Filter "Name='$Name'" }

# The exe a service command line starts: the first argument.
function Get-ServiceExe([string]$PathName) {
    if ($PathName -match '^\s*"([^"]+)"') { return $Matches[1] }
    if ($PathName -match '^\s*(\S+)') { return $Matches[1] }
    return ''
}

function Stop-HostService {
    $svc = Get-Service -Name $Name -ErrorAction SilentlyContinue
    if (-not $svc -or $svc.Status -eq 'Stopped') { return }
    $procId = (Get-HostService).ProcessId
    Stop-Service -Name $Name -Force
    $svc.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(30))
    # "Stopped" comes before the process is gone, and its exe cannot be
    # replaced while it runs; its agent ends with it.
    if ($procId) { Wait-Process -Id $procId -Timeout 30 -ErrorAction SilentlyContinue }
    if ($procId -and (Get-Process -Id $procId -ErrorAction SilentlyContinue)) {
        throw "service $Name stopped but its process $procId is still running"
    }
    Say "stopped the $Name service"
}

function Remove-HostService {
    if (-not (Get-Service -Name $Name -ErrorAction SilentlyContinue)) { return $false }
    Stop-HostService
    Invoke-Native 'sc.exe' @('delete', $Name)
    for ($i = 0; $i -lt 50 -and (Get-Service -Name $Name -ErrorAction SilentlyContinue); $i++) {
        Start-Sleep -Milliseconds 200
    }
    if (Get-Service -Name $Name -ErrorAction SilentlyContinue) {
        throw "service $Name is marked for deletion but still there; close the Services window and try again"
    }
    return $true
}

# The install folder's owner and DACL, exactly: owned by Administrators;
# SYSTEM and Administrators full control, Users read and run, and OWNER
# RIGHTS read and run (whoever owns a file made in it gets no more than that
# from owning it, no right to change its ACL); each passed on to everything
# made in it; nothing inherited from above.
# Review of #107 (round 2, item 1): and nothing else. An ACE the folder had
# before stays no more (one for CREATOR GROUP would pass a write right on to
# the primary group of whoever makes a file, Domain Users, say).
$FolderGrants = @(
    @('S-1-5-18', 'FullControl'),
    @('S-1-5-32-544', 'FullControl'),
    @('S-1-5-32-545', 'ReadAndExecute'),
    @('S-1-3-4', 'ReadAndExecute')
)

function New-FolderSecurity {
    $sec = New-Object Security.AccessControl.DirectorySecurity
    $sec.SetAccessRuleProtection($true, $false)
    $sec.SetOwner((New-Object Security.Principal.SecurityIdentifier 'S-1-5-32-544'))
    foreach ($g in $FolderGrants) {
        $sid = New-Object Security.Principal.SecurityIdentifier $g[0]
        $sec.AddAccessRule((New-Object Security.AccessControl.FileSystemAccessRule($sid, $g[1],
            'ContainerInherit, ObjectInherit', 'None', 'Allow')))
    }
    return $sec
}

# An owner and DACL as text, to compare: the owner, whether the DACL is
# protected (nothing inherited from above), and every ACE (SID, allow or
# deny, rights, inheritance and propagation flags, inherited or not), sorted.
function Get-AclText([Security.AccessControl.FileSystemSecurity]$Sec) {
    $aces = @(foreach ($r in $Sec.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
        '{0} {1} 0x{2:x} {3} {4} {5}' -f $r.IdentityReference.Value, $r.AccessControlType, [int]$r.FileSystemRights,
            [int]$r.InheritanceFlags, [int]$r.PropagationFlags, $(if ($r.IsInherited) { 'inherited' } else { 'explicit' })
    })
    [Array]::Sort($aces)
    $owner = $Sec.GetOwner([Security.Principal.SecurityIdentifier])
    return "owner $(if ($owner) { $owner.Value } else { 'none' }), protected $($Sec.AreAccessRulesProtected): $($aces -join '; ')"
}

# Review of #107 (round 2, item 1): the folder given exactly that owner and
# DACL through one handle on the folder itself (refused when it is a link,
# not a folder or not where its name says), and read back through that
# handle: refused unless it then has exactly that. Set this way, nothing is
# passed on to what is already in the folder; the files Setup puts there
# are set one by one (Set-ManagedFileAcl).
function Lock-InstallFolder([string]$Dir) {
    Import-Native
    $want = New-FolderSecurity
    $got = New-Object Security.AccessControl.DirectorySecurity
    $got.SetSecurityDescriptorBinaryForm([JerisLinkSetup.PlainFile]::LockFolder($Dir, $want.GetSecurityDescriptorBinaryForm()))
    $wantText = Get-AclText $want
    $gotText = Get-AclText $got
    if ($gotText -cne $wantText) {
        throw "refused to install into $Dir`: not locked down ($gotText; wanted $wantText)"
    }
}

# Review of #107 (item 1): a new folder made with that owner and DACL in
# place from the start (never with what the folder above would pass on), so
# nobody else can write in it before it is locked down; refused when
# something is already there, and checked once made.
function New-LockedFolder([string]$Dir) {
    if (Test-Path -LiteralPath $Dir) { throw "$Dir is already there" }
    $want = New-FolderSecurity
    [IO.Directory]::CreateDirectory($Dir, $want) | Out-Null
    # Read through .NET, not Get-Acl: Windows PowerShell started from
    # PowerShell 7 finds 7's Microsoft.PowerShell.Security first on
    # PSModulePath and cannot load it.
    $got = New-Object Security.AccessControl.DirectorySecurity -ArgumentList $Dir, ([Security.AccessControl.AccessControlSections]'Owner, Access')
    $wantText = Get-AclText $want
    $gotText = Get-AclText $got
    if ($gotText -cne $wantText) { throw "$Dir was not made locked down ($gotText; wanted $wantText)" }
}

function Test-ServiceFolder([string]$Dir) {
    $check = (& $CheckExe --check-service-folder $Dir) -join ' '
    $checkExit = $LASTEXITCODE
    if ($checkExit -ne 0 -or $check -notmatch '^service folder ok: ') {
        throw "refused to install into $Dir`: $check (exit $checkExit)"
    }
    return $check
}

# PlainFile, compiled here. Add-Type compiles through %TEMP%, a folder of
# this administrator's that the same user's programs may change without
# elevation, and loads what it compiled: a new folder only SYSTEM and
# Administrators may change instead.
function Import-Native {
    if ('JerisLinkSetup.PlainFile' -as [type]) { return }
    $tmp = [IO.Path]::Combine([Environment]::GetFolderPath('Windows'), 'Temp\JerisLinkHostSetup-' + [guid]::NewGuid().ToString('N'))
    New-LockedFolder $tmp
    $tmpWas = $env:TMP
    $tempWas = $env:TEMP
    try {
        $env:TMP = $tmp
        $env:TEMP = $tmp
        Add-Type -TypeDefinition $NativeSource -Language CSharp
    } finally {
        $env:TMP = $tmpWas
        $env:TEMP = $tempWas
        Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# Review of #107 (round 3, item 1): who may change a file, from its owner
# and DACL read through one handle that nobody else may write to or delete
# while it is open (refused when it is open for that now): $null when it is
# owned by SYSTEM, Administrators or TrustedInstaller and no allow ACE gives
# anyone else (OWNER RIGHTS aside: that is the owner) a right to change its
# contents, attributes, ACL or owner, or to delete it; else why not.
$TrustedSids = @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')
# FILE_WRITE_DATA, FILE_APPEND_DATA, FILE_WRITE_EA, FILE_WRITE_ATTRIBUTES,
# DELETE, WRITE_DAC, WRITE_OWNER, GENERIC_ALL, GENERIC_WRITE.
$ChangeRights = 0x2 -bor 0x4 -bor 0x10 -bor 0x100 -bor 0x10000 -bor 0x40000 -bor 0x80000 -bor 0x10000000 -bor 0x40000000
$AllowAceTypes = @('AccessAllowed', 'AccessAllowedCompound', 'AccessAllowedObject', 'AccessAllowedCallback', 'AccessAllowedCallbackObject')
function Get-UntrustedChange([string]$Path) {
    $f = Open-ToCheck $Path
    if ($f -is [string]) { return $f }
    if ($null -eq $f) { return 'it is gone' }
    try { return Get-UntrustedHandle $f } finally { $f.Dispose() }
}

# The file at $Path opened with OpenToCheck; $null when nothing is there; why
# not (a string) when another program has it open to write to it or delete it.
function Open-ToCheck([string]$Path) {
    try {
        return [JerisLinkSetup.PlainFile]::OpenToCheck($Path)
    } catch {
        $e = $_.Exception
        while ($e -and $e -isnot [ComponentModel.Win32Exception]) { $e = $e.InnerException }
        if ($e -and $e.NativeErrorCode -eq 32) { return 'it is open in another program that may write to it or delete it' }
        throw
    }
}

# Review of #107 (round 8, item 1): the same, for a file already open with
# OpenToCheck, so what is then read through that handle is what was checked.
function Get-UntrustedHandle([JerisLinkSetup.PlainFile]$f) {
    if ($null -ne $f.Problem) { return $f.Problem }
    $sd = New-Object Security.AccessControl.RawSecurityDescriptor -ArgumentList $f.Security(), 0
    if ($null -eq $sd.Owner) { return 'it has no owner' }
    if ($TrustedSids -notcontains $sd.Owner.Value) { return "owned by $($sd.Owner.Value)" }
    if ($null -eq $sd.DiscretionaryAcl) { return 'it has no DACL (anyone may change it)' }
    foreach ($ace in $sd.DiscretionaryAcl) {
        $type = "$($ace.AceType)"
        if ($ace -isnot [Security.AccessControl.KnownAce]) { return "an ACE of type $type this cannot read" }
        if ($AllowAceTypes -notcontains $type -or ($ace.AccessMask -band $ChangeRights) -eq 0) { continue }
        $sid = $ace.SecurityIdentifier.Value
        if ($TrustedSids -contains $sid -or $sid -eq 'S-1-3-4') { continue }
        return ('{0} may change it (0x{1:x})' -f $sid, $ace.AccessMask)
    }
    return $null
}

# Why Setup does not go on over $Path, a file an earlier install left in
# $Dir that someone other than SYSTEM, Administrators and TrustedInstaller
# owns or may change ($Why), and what to do instead.
function Get-NotSafeText([string]$Dir, [string]$Path, [string]$Why) {
    if ((Split-Path -Leaf $Path) -match '^unins\d{3}\.') {
        return ("$Path is not safe to go on with: $Why. Setup appends to that install's uninstall log, and Uninstall" +
            " runs what it lists as an administrator; nothing was changed. Delete the unins###.* files in $Dir" +
            ' (do not run that uninstaller), then run Setup again: it writes a new uninstall log.')
    }
    return ("$Path is not safe to go on with: $Why. Uninstall and the $Name service run the files of that install as an" +
        ' administrator, and Setup would make it look like one of its own; nothing was changed. Do not uninstall that install:' +
        " stop and delete the $Name service (sc.exe stop $Name, then sc.exe delete $Name), delete $Dir, then run Setup again.")
}

# Review of #107 (round 9, item 1): before -Prepare changes anything (an
# owner or ACL, the service, what Setup records), each file an earlier
# install left in $Dir that Setup keeps there (Uninstall and the service run
# them as an administrator) is opened so nobody else may write to it or
# delete it while it is open, and looked at: a plain file, owned by SYSTEM,
# Administrators or TrustedInstaller, nobody else may change it. When one is
# not, Setup stops here: once -Prepare had set its owner and ACL, or put it
# back from a copy, what someone else wrote in it could no longer be told.
function Assert-OldFilesTrusted([string]$Dir) {
    if (-not (Test-Path -LiteralPath $Dir -PathType Container)) { return }
    Import-Native
    foreach ($n in @($ManagedFiles) + @(Get-ChildItem -LiteralPath $Dir -Force -Name | Where-Object { $_ -match '^unins\d{3}\.' })) {
        $path = Join-Path $Dir $n
        $f = Open-ToCheck $path
        if ($null -eq $f) { continue }
        if ($f -is [string]) { throw (Get-NotSafeText $Dir $path $f) }
        try {
            if ($null -ne $f.Problem) { throw "$path is not a plain file: $($f.Problem)" }
            $why = Get-UntrustedHandle $f
        } finally {
            $f.Dispose()
        }
        if ($null -ne $why) { throw (Get-NotSafeText $Dir $path $why) }
    }
}

# Review of #107 (item 2): the files Setup put in the folder, and only
# those: owned by Administrators, their ACL only what they inherit from the
# folder. Each has to be a plain file with one name (no link, no hard link
# that is also a file somewhere else), and icacls changes that name itself
# (/L), so nothing outside the folder is changed.
# Review of #107 (round 2, item 2): Setup's own files are every unins###.*,
# the names Setup 6.7 looks for when it picks the uninstall log to append to.
# Review of #107 (round 3, item 1): every file is checked before any is
# changed. With -CheckReused (-Prepare: before Setup goes on with an earlier
# install's unins###.*), each of those is refused unless only SYSTEM,
# Administrators and TrustedInstaller own it or may change it, before its
# owner and ACL are set: once set, what someone else wrote in it could no
# longer be told.
function Set-ManagedFileAcl([string]$Dir, [switch]$CheckReused) {
    Import-Native
    $inherited = @(foreach ($r in (New-FolderSecurity).GetAccessRules($true, $false, [Security.Principal.SecurityIdentifier])) {
        '{0} {1} 0x{2:x} 0 0 inherited' -f $r.IdentityReference.Value, $r.AccessControlType, [int]$r.FileSystemRights
    })
    [Array]::Sort($inherited)
    $wantFile = "owner S-1-5-32-544, protected False: $($inherited -join '; ')"
    $uninstaller = @(Get-ChildItem -LiteralPath $Dir -Force -Name | Where-Object { $_ -match '^unins\d{3}\.' })
    $files = New-Object System.Collections.Generic.List[string]
    foreach ($n in @($ManagedFiles) + $uninstaller) {
        $path = Join-Path $Dir $n
        $problem = [JerisLinkSetup.PlainFile]::Check($path)
        if ($null -ne $problem) {
            if ($problem -eq '') { continue }
            throw "$path is not a plain file: $problem"
        }
        if ($CheckReused -and $n -match '^unins\d{3}\.') {
            $why = Get-UntrustedChange $path
            if ($null -ne $why) { throw (Get-NotSafeText $Dir $path $why) }
        }
        $files.Add($path)
    }
    foreach ($path in $files) {
        Invoke-Native 'icacls.exe' @($path, '/setowner', '*S-1-5-32-544', '/L', '/C', '/Q')
        Invoke-Native 'icacls.exe' @($path, '/reset', '/L', '/C', '/Q')
        # Review of #107 (round 2, item 1): and checked: owned by
        # Administrators, with what the folder passes on and nothing else.
        $got = Get-AclText (New-Object Security.AccessControl.FileSecurity -ArgumentList $path, ([Security.AccessControl.AccessControlSections]'Owner, Access'))
        if ($got -cne $wantFile) { throw "$path is not locked down ($got; wanted $wantFile)" }
    }
}

# The source the service's events are shown with: the .NET message file,
# whose every event ID is "%1".
function Register-EventSource {
    if (-not (Test-Path -LiteralPath $EventSourceKey)) { New-Item -Path $EventSourceKey -Force | Out-Null }
    New-ItemProperty -LiteralPath $EventSourceKey -Name EventMessageFile -PropertyType ExpandString -Force -Value '%SystemRoot%\Microsoft.NET\Framework64\v4.0.30319\EventLogMessages.dll' | Out-Null
    New-ItemProperty -LiteralPath $EventSourceKey -Name TypesSupported -PropertyType DWord -Value 7 -Force | Out-Null
}

function Unregister-EventSource {
    if (Test-Path -LiteralPath $EventSourceKey) {
        Remove-Item -LiteralPath $EventSourceKey -Recurse -Force
        Say "removed the $Name event source"
    }
}

# A DWORD value, or $null when the key or the value is not there.
function Get-Dword([string]$Key, [string]$Value) {
    $k = Get-Item -LiteralPath $Key -ErrorAction SilentlyContinue
    if (-not $k) { return $null }
    $v = $k.GetValue($Value, $null)
    if ($null -eq $v) { return $null }
    return [int]$v
}

function Set-Dword([string]$Key, [string]$Value, [int]$Data) {
    if (-not (Test-Path -LiteralPath $Key)) { New-Item -Path $Key -Force | Out-Null }
    New-ItemProperty -LiteralPath $Key -Name $Value -PropertyType DWord -Value $Data -Force | Out-Null
}

function Remove-Value([string]$Key, [string]$Value) {
    if ($null -ne (Get-Dword $Key $Value)) { Remove-ItemProperty -LiteralPath $Key -Name $Value -Force }
}

# SoftwareSASGeneration back to what it was before this installer set it,
# unless someone changed it since. Forgets what was recorded.
function Restore-SasPolicy {
    $set = Get-Dword $SetupKey 'SasSet'
    if ($null -eq $set) { return }
    $now = Get-Dword $PolicyKey $SasValue
    if ($now -ne $set) {
        Say "kept $SasValue=$now (changed since this installer set $set)"
    } elseif ((Get-Dword $SetupKey 'SasBeforeAbsent') -eq 1) {
        Remove-Value $PolicyKey $SasValue
        Say "removed $SasValue (it was not set before)"
    } elseif ($null -eq (Get-Dword $SetupKey 'SasBefore')) {
        Remove-Value $PolicyKey $SasValue
        Say "removed $SasValue (what it was before is not recorded)"
    } else {
        $before = Get-Dword $SetupKey 'SasBefore'
        Set-Dword $PolicyKey $SasValue $before
        Say "put $SasValue back to $before"
    }
    foreach ($v in 'SasSet', 'SasBefore', 'SasBeforeAbsent') { Remove-Value $SetupKey $v }
}

function Set-SasPolicy {
    $now = Get-Dword $PolicyKey $SasValue
    $set = Get-Dword $SetupKey 'SasSet'
    # Review of #107 (item 3): what Uninstall puts back is the latest value
    # this installer did not set. An upgrade keeps the record while the
    # value is still the one this installer set; one changed since (by
    # hand, a policy) is recorded as the value before instead.
    if ($null -eq $set -or $now -ne $set) {
        if ($null -ne $set) { Say "$SasValue is $(if ($null -eq $now) { 'not set' } else { $now }), not $set as this installer set it: recorded as the value before" }
        if ($null -eq $now) { Set-Dword $SetupKey 'SasBeforeAbsent' 1; Remove-Value $SetupKey 'SasBefore' }
        else { Set-Dword $SetupKey 'SasBefore' $now; Remove-Value $SetupKey 'SasBeforeAbsent' }
    }
    $want = $(if ($null -eq $now) { 0 } else { $now }) -bor $SasServices
    if ($now -ne $want) { Set-Dword $PolicyKey $SasValue $want }
    Set-Dword $SetupKey 'SasSet' $want
    Say "$SasValue=$want (was $(if ($null -eq $now) { 'not set' } else { $now }))"
}

# With -OnlyFor, a rule for another exe stays.
function Remove-FirewallRules([string]$OnlyFor) {
    foreach ($r in $FirewallRules) {
        $rule = Get-NetFirewallRule -Name $r.Name -ErrorAction SilentlyContinue
        if (-not $rule) { continue }
        if ($OnlyFor) {
            $program = [Environment]::ExpandEnvironmentVariables(($rule | Get-NetFirewallApplicationFilter).Program)
            if (-not [string]::Equals($program, $OnlyFor, [StringComparison]::OrdinalIgnoreCase)) {
                Say "kept firewall rule $($r.Name): it is for $program, not $OnlyFor"
                continue
            }
        }
        Remove-NetFirewallRule -Name $r.Name
        Say "removed firewall rule $($r.Name)"
    }
}

function Add-FirewallRules([string]$Exe) {
    Remove-FirewallRules
    foreach ($r in $FirewallRules) {
        New-NetFirewallRule -Name $r.Name -DisplayName $r.DisplayName -Group 'JerisLink Host' `
            -Description 'JerisLink host: viewers on the tailnet only (installed by JerisLink Host setup).' `
            -Direction Inbound -Action Allow -Enabled True -Profile Any -Program $Exe `
            -Protocol $r.Protocol -LocalPort $r.Port -RemoteAddress $TailnetRemote | Out-Null
        $app = Get-NetFirewallRule -Name $r.Name | Get-NetFirewallApplicationFilter
        if (-not [string]::Equals([Environment]::ExpandEnvironmentVariables($app.Program), $Exe, [StringComparison]::OrdinalIgnoreCase)) {
            throw "firewall rule $($r.Name) is for [$($app.Program)], not [$Exe]"
        }
        Say "firewall rule $($r.Name): $($r.Protocol) $($r.Port) from $($TailnetRemote -join ', ')"
    }
}

function Get-InnerMessage($ErrorRecord) {
    $e = $ErrorRecord.Exception
    while ($e.InnerException) { $e = $e.InnerException }
    return $e.Message
}

# Send to > JerisLink of every user profile, when it points at $Exe.
# Review of #107 (item 4): opened once, by its usual path in the profile,
# without following a link at its name, and kept unless it is a plain file
# with one name at that very path (no link on the way, the profile folder
# included). What it points at is read, and it is deleted, through that
# same handle, so the file checked is the file deleted. One that cannot be
# checked is kept, and the others are still looked at.
# Review of #107 (round 2, item 5): one checked as this exe's that cannot be
# deleted is not kept quietly: once the others are looked at, that fails
# -Uninstall, so Uninstall stops before it deletes any file.
function Remove-SendToShortcuts([string]$Exe) {
    Import-Native
    $failed = New-Object System.Collections.Generic.List[string]
    $profiles = Get-ChildItem -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList'
    foreach ($p in $profiles) {
        $root = $p.GetValue('ProfileImagePath', $null)
        if (-not $root) { continue }
        $path = [IO.Path]::Combine([Environment]::ExpandEnvironmentVariables($root), 'AppData\Roaming\Microsoft\Windows\SendTo\JerisLink.lnk')
        $f = $null
        $ours = $false
        try {
            $f = [JerisLinkSetup.PlainFile]::OpenToDelete($path)
            if (-not $f) { continue }
            if ($null -ne $f.Problem) { Say "kept $path`: $($f.Problem)"; continue }
            $target = [JerisLinkSetup.PlainFile]::LinkTarget($f.Read(1MB))
            if (-not [string]::Equals($target, $Exe, [StringComparison]::OrdinalIgnoreCase)) { continue }
            $ours = $true
            $f.Delete()
            Say "removed $path"
        } catch {
            if ($ours) {
                $failed.Add("$path ($(Get-InnerMessage $_))")
                Say "could not remove $path`: $(Get-InnerMessage $_)"
            } else {
                Say "kept $path`: $(Get-InnerMessage $_)"
            }
        } finally {
            if ($f) { $f.Dispose() }
        }
    }
    if ($failed.Count) { throw "could not remove the Send to shortcut to $Exe`: $($failed -join '; ')" }
}

function Remove-KeyIfEmpty([string]$Key) {
    $k = Get-Item -LiteralPath $Key -ErrorAction SilentlyContinue
    if ($k -and $k.SubKeyCount -eq 0 -and $k.ValueCount -eq 0) {
        Remove-Item -LiteralPath $Key -Force
        return $true
    }
    return $false
}

# Review of #107 (round 7, item 1): when Setup does not finish (StopSetup,
# a failure, a cancel), it rolls back what it did (Inno Setup 6.7.1:
# Setup.Install.pas, PerformInstall): the files that were there stay with
# Setup's new contents, the Apps entry and the Start menu shortcut are
# deleted, and -Prepare has stopped the service. So -Prepare records, before
# Setup changes anything, what was there (Save-OldInstall), and -Restore
# puts it back (Invoke-Restore). Both go through Setup's locked-down run
# folder (-Backup), which only SYSTEM and Administrators may change.
# Round 8, item 1: what -Prepare records is only what nobody but SYSTEM,
# Administrators and TrustedInstaller could change before Setup.
function Get-Sha256([string]$Path) {
    $stream = [IO.File]::OpenRead($Path)
    try {
        $sha = [Security.Cryptography.SHA256]::Create()
        try { return ([BitConverter]::ToString($sha.ComputeHash($stream)) -replace '-', '') } finally { $sha.Dispose() }
    } finally {
        $stream.Dispose()
    }
}

# Every value of Setup's Apps entry (64-bit view), as it is (REG_EXPAND_SZ
# not expanded); $null when there is no entry.
function Read-UninstallEntry {
    $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine', 'Registry64')
    try {
        $k = $base.OpenSubKey($UninstallSubKey)
        if (-not $k) { return $null }
        try {
            $values = @(foreach ($n in $k.GetValueNames()) {
                [pscustomobject]@{ Name = $n; Kind = [string]$k.GetValueKind($n)
                    Value = $k.GetValue($n, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames) }
            })
            return [pscustomobject]@{ Values = $values }
        } finally {
            $k.Close()
        }
    } finally {
        $base.Close()
    }
}

# An entry as text, to compare: every value (name, kind, data), sorted.
function Get-EntryText($Entry) {
    if ($null -eq $Entry) { return '(no entry)' }
    $lines = [string[]]@(foreach ($v in @($Entry.Values)) { '{0} [{1}] = {2}' -f $v.Name, $v.Kind, (@($v.Value) -join '|') })
    [Array]::Sort($lines, [StringComparer]::Ordinal)
    return $lines -join '; '
}

function ConvertTo-RegData($Value, [string]$Kind) {
    if ($Kind -eq 'String' -or $Kind -eq 'ExpandString') { return [string]$Value }
    if ($Kind -eq 'DWord') { return [int]$Value }
    if ($Kind -eq 'QWord') { return [long]$Value }
    if ($Kind -eq 'MultiString') { return ,[string[]]@($Value) }
    if ($Kind -eq 'Binary') { return ,[byte[]]@($Value) }
    throw "a value of kind $Kind cannot be put back"
}

# The entry made again with exactly these values (and no other).
function Write-UninstallEntry($Entry) {
    $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine', 'Registry64')
    try {
        $base.DeleteSubKeyTree($UninstallSubKey, $false)
        $k = $base.CreateSubKey($UninstallSubKey)
        try {
            foreach ($v in @($Entry.Values)) {
                $k.SetValue([string]$v.Name, (ConvertTo-RegData $v.Value ([string]$v.Kind)), [Microsoft.Win32.RegistryValueKind]([string]$v.Kind))
            }
        } finally {
            $k.Close()
        }
    } finally {
        $base.Close()
    }
}

# What was there before Setup, recorded in $To: copies of the files Setup
# keeps in the folder and of the Start menu shortcut, and in old-install.xml
# the folder, which files, the SHA-256 of each copy, every value of the Apps
# entry and the service's state. Recorded once: run again (Setup's Back,
# then Install), what was recorded first stays.
# Review of #107 (round 8, item 1): run before -Prepare changes any owner or
# ACL. Each file is opened so nobody else may write to it or delete it while
# it is open, looked at (Get-UntrustedHandle: a plain file, owned by SYSTEM,
# Administrators or TrustedInstaller, nobody else may change it) and read
# through that one handle. Uninstall runs host-setup.ps1 and the uninstaller
# as an administrator, and a copy put back gets the folder's ACL: what
# someone else could change before Setup would come back trusted.
# Round 9, item 1: Assert-OldFilesTrusted has stopped Setup before this
# when any of them fails; one that fails here (changed since) stops it too,
# before anything is recorded or changed.
$MaxCopy = 512MB
function Save-OldInstall([string]$Dir, [string]$To, $Service) {
    $state = Join-Path $To 'old-install.xml'
    if (Test-Path -LiteralPath $state) {
        Say "kept what was recorded before Setup in $To"
        return
    }
    Import-Native
    $paths = @()
    if (Test-Path -LiteralPath $Dir -PathType Container) {
        $paths = @(@($ManagedFiles) + @(Get-ChildItem -LiteralPath $Dir -Force -Name | Where-Object { $_ -match '^unins\d{3}\.' }) |
            ForEach-Object { Join-Path $Dir $_ })
    }
    $copies = [ordered]@{}
    foreach ($p in @($paths) + @($ShortcutPath)) {
        $f = Open-ToCheck $p
        if ($null -eq $f) { continue }
        $why = $null
        if ($f -is [string]) {
            $why = $f
        } else {
            try {
                # The Start menu shortcut is not run as an administrator by
                # Uninstall or the service: only checked a plain file.
                if ($p -eq $ShortcutPath) { $why = $f.Problem }
                elseif ($null -ne $f.Problem) { throw "$p is not a plain file: $($f.Problem)" }
                else { $why = Get-UntrustedHandle $f }
                if ($null -eq $why) { $copies[$p] = $f.Read($MaxCopy) }
            } finally {
                $f.Dispose()
            }
        }
        if ($null -eq $why) { continue }
        if ($p -eq $ShortcutPath) { Say "not recorded: $p ($why); it is not put back"; continue }
        throw (Get-NotSafeText $Dir $p $why)
    }
    $entry = Read-UninstallEntry
    if (-not $copies.Count -and $null -eq $entry -and -not $Service) {
        Say 'nothing installed before Setup: nothing recorded to put back'
        return
    }
    if (Test-Path -LiteralPath $To) { Remove-Item -LiteralPath $To -Recurse -Force }
    New-Item -ItemType Directory -Path $To -Force | Out-Null
    $files = Join-Path $To 'files'
    New-Item -ItemType Directory -Path $files -Force | Out-Null
    $names = New-Object System.Collections.Generic.List[string]
    $hashes = @{}
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        foreach ($p in $copies.Keys) {
            $bytes = [byte[]]$copies[$p]
            if ($p -eq $ShortcutPath) { $key = 'shortcut.lnk'; $copy = Join-Path $To $key } else { $key = Split-Path -Leaf $p; $copy = Join-Path $files $key; $names.Add($key) }
            [IO.File]::WriteAllBytes($copy, $bytes)
            $hashes[$key] = [BitConverter]::ToString($sha.ComputeHash($bytes)) -replace '-', ''
        }
    } finally {
        $sha.Dispose()
    }
    $shortcut = $hashes.ContainsKey('shortcut.lnk')
    $svc = $null
    if ($Service) { $svc = [pscustomobject]@{ State = [string]$Service.State; StartMode = [string]$Service.StartMode; PathName = [string]$Service.PathName } }
    $record = [pscustomobject]@{ Folder = $Dir; Files = [string[]]$names; Hashes = $hashes; Shortcut = $shortcut; Entry = $entry; Service = $svc }
    $record | Export-Clixml -LiteralPath "$state.tmp" -Depth 10
    [IO.File]::Move("$state.tmp", $state)
    Say ("recorded what was there before Setup, to put back if Setup does not finish: {0} files in {1}{2}{3}{4} ({5})" -f $names.Count, $Dir,
        $(if ($shortcut) { ', the Start menu shortcut' } else { '' }), $(if ($null -ne $entry) { ', the Apps entry' } else { '' }),
        $(if ($svc) { ", the $Name service ($($svc.State))" } else { '' }), $state)
}

# Review of #107 (round 8, item 1): a copy is put back only when it still
# has the SHA-256 Save-OldInstall recorded for what it read.
function Assert-Recorded($Rec, [string]$Key, [string]$Copy) {
    $want = $null
    if ($Rec.Hashes) { $want = $Rec.Hashes[$Key] }
    if (-not $want) { throw "no SHA-256 recorded for $Key" }
    $got = Get-Sha256 $Copy
    if ($got -cne $want) { throw "the copy $Copy is not what was recorded (SHA-256 $got, recorded $want)" }
}

# What Save-OldInstall recorded, put back: each file and the shortcut that
# differ from what was recorded (refused when what is at their path is not a
# plain file), the folder checked and locked down first; the Apps entry
# made again with every value it had, read back; the service started when it
# was running. Everything is tried; what failed is an error at the end.
function Invoke-Restore([string]$Dir) {
    $state = Join-Path $Backup 'old-install.xml'
    if (-not (Test-Path -LiteralPath $state -PathType Leaf)) {
        Say 'nothing was recorded before Setup: nothing to put back'
        return
    }
    $rec = Import-Clixml -LiteralPath $state
    if (-not [string]::Equals([string]$rec.Folder, $Dir, [StringComparison]::OrdinalIgnoreCase)) {
        throw "$state is for $($rec.Folder), not $Dir"
    }
    Import-Native
    $errors = New-Object System.Collections.Generic.List[string]
    $names = @($rec.Files | Where-Object { $_ })
    if ($names.Count) {
        try {
            if (-not (Test-Path -LiteralPath $Dir)) {
                New-LockedFolder $Dir
                Say "made $Dir again"
            }
            Lock-InstallFolder $Dir
            Say "locked down $Dir; $(Test-ServiceFolder $Dir)"
            foreach ($n in $names) {
                try {
                    if ([string]$n -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]*$') { throw "'$n' is not a file name" }
                    $src = Join-Path (Join-Path $Backup 'files') $n
                    $dst = Join-Path $Dir $n
                    $problem = [JerisLinkSetup.PlainFile]::Check($src)
                    if ($null -ne $problem) { throw "the copy $src is not a plain file ($(if ($problem) { $problem } else { 'it is gone' }))" }
                    Assert-Recorded $rec $n $src
                    $problem = [JerisLinkSetup.PlainFile]::Check($dst)
                    if ($null -eq $problem -and (Get-Sha256 $src) -ceq (Get-Sha256 $dst)) { continue }
                    if ($problem) { throw "$dst is not a plain file: $problem" }
                    [IO.File]::Copy($src, $dst, $true)
                    Say "put back $dst"
                } catch {
                    $errors.Add("$n`: $($_.Exception.Message)")
                }
            }
            Set-ManagedFileAcl $Dir
        } catch {
            $errors.Add("the files in $Dir`: $($_.Exception.Message)")
        }
    }
    if ($rec.Shortcut) {
        try {
            $src = Join-Path $Backup 'shortcut.lnk'
            $problem = [JerisLinkSetup.PlainFile]::Check($src)
            if ($null -ne $problem) { throw "the copy $src is not a plain file ($(if ($problem) { $problem } else { 'it is gone' }))" }
            Assert-Recorded $rec 'shortcut.lnk' $src
            $problem = [JerisLinkSetup.PlainFile]::Check($ShortcutPath)
            if (-not ($null -eq $problem -and (Get-Sha256 $src) -ceq (Get-Sha256 $ShortcutPath))) {
                if ($problem) { throw "$ShortcutPath is not a plain file: $problem" }
                [IO.File]::Copy($src, $ShortcutPath, $true)
                Say "put back $ShortcutPath"
            }
        } catch {
            $errors.Add("the Start menu shortcut: $($_.Exception.Message)")
        }
    }
    if ($null -ne $rec.Entry) {
        try {
            $want = Get-EntryText $rec.Entry
            if ((Get-EntryText (Read-UninstallEntry)) -cne $want) {
                Write-UninstallEntry $rec.Entry
                $got = Get-EntryText (Read-UninstallEntry)
                if ($got -cne $want) { throw "it is [$got] once put back, not [$want]" }
                Say "put back the Apps entry ($UninstallKey)"
            }
        } catch {
            $errors.Add("the Apps entry: $($_.Exception.Message)")
        }
    }
    if ($null -ne $rec.Service -and [string]$rec.Service.State -eq 'Running') {
        try {
            $svc = Get-Service -Name $Name -ErrorAction SilentlyContinue
            if (-not $svc) { throw 'it is not there any more' }
            if ($svc.Status -ne 'Running') {
                Start-Service -Name $Name
                $svc.WaitForStatus('Running', [TimeSpan]::FromSeconds(30))
                Say "started the $Name service again"
            }
        } catch {
            $errors.Add("the $Name service: $($_.Exception.Message)")
        }
    }
    if ($errors.Count) { throw ('not all of the install there was before Setup was put back: ' + ($errors -join '; ')) }
    Say "put back the install there was before Setup ($Dir)"
}

function Invoke-Prepare([string]$Dir) {
    Say (Test-ServiceFolder $Dir)
    $svc = Get-HostService
    # Review of #107 (round 9, item 1): an earlier install's file someone
    # else owns or may change stops Setup here, before anything is changed
    # (an owner or ACL, the service; Setup has not written the Apps entry).
    Assert-OldFilesTrusted $Dir
    # Review of #107 (round 7, item 1): what is there is recorded before
    # Setup changes it. Round 8, item 1: and before this changes any owner
    # or ACL (Lock-InstallFolder, Set-ManagedFileAcl), so a file someone
    # else could change is still seen as such, and not recorded.
    if ($Backup) { Save-OldInstall $Dir $Backup $svc }
    # Review of #107 (item 1; round 2, item 1): Setup copies the files into
    # the folder and runs this script as an administrator, so the folder
    # gets exactly its owner and DACL (checked by reading it back, and again
    # by the exe, now as the exe's folder) before Setup writes.
    if (-not (Test-Path -LiteralPath $Dir)) {
        New-LockedFolder $Dir
        Say "made $Dir"
    }
    Lock-InstallFolder $Dir
    Say "locked down $Dir; $(Test-ServiceFolder $Dir)"
    # Review of #107 (round 2, item 2): Setup opens its uninstall log
    # (unins###.dat) and replaces its files before -Install runs, so they
    # are checked here, before Setup writes: each a plain file with one name
    # (refused when it is a link, a hard link or a folder), then set.
    # Review of #107 (round 3, item 1): an earlier install's unins###.* that
    # someone else owns or may change is refused before that.
    Set-ManagedFileAcl $Dir -CheckReused
    Say "checked the files Setup keeps in $Dir"
    if ($svc) {
        Say "$Name service there: $($svc.State), $($svc.StartMode), $($svc.PathName)"
        Stop-HostService
    }
}

function Invoke-Install([string]$Dir) {
    $exe = Join-Path $Dir $ExeName
    if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { throw "no $exe" }
    # The folder checked again, and set again, before its files are.
    Say (Test-ServiceFolder $Dir)
    Lock-InstallFolder $Dir
    Set-ManagedFileAcl $Dir
    Say "locked down $Dir"
    # The check the service makes when it starts, before there is a service,
    # by Setup's own exe. Only the path it prints is registered.
    $check = (& $CheckExe --check-service-path $exe) -join ' '
    $checkExit = $LASTEXITCODE
    $verified = if ($checkExit -eq 0 -and $check -match '^service path ok: (.+)$') { $Matches[1] } else { $null }
    if (-not $verified -or -not [string]::Equals($verified, $exe, [StringComparison]::OrdinalIgnoreCase)) {
        throw "refused to register the $Name service: $check (exit $checkExit)"
    }
    Say $check

    # An upgrade keeps the start type the user chose (autostart on or off).
    $startType = 'Automatic'
    $old = Get-HostService
    if ($old) {
        $startType = switch ($old.StartMode) { 'Manual' { 'Manual' } 'Disabled' { 'Disabled' } default { 'Automatic' } }
        Say "replacing the $Name service ($($old.PathName))"
    }
    Remove-HostService | Out-Null
    Register-EventSource
    $logPath = Join-Path (Split-Path -Parent $verified) 'host.log'
    $binPath = @((ConvertTo-ArgText $verified), '--service', '--log', (ConvertTo-ArgText $logPath)) -join ' '
    New-Service -Name $Name -BinaryPathName $binPath -DisplayName 'JerisLink Host' `
        -Description 'JerisLink host: shows this PC to JerisLink viewers on the tailnet (starts the host in the console session).' `
        -StartupType $startType | Out-Null
    $registered = (Get-HostService).PathName
    if ($registered -cne $binPath) {
        Remove-HostService | Out-Null
        throw "refused to register the $Name service: the SCM has [$registered], not [$binPath]"
    }
    # The service itself restarts its agent; this is for the service.
    Invoke-Native 'sc.exe' @('failure', $Name, 'reset=', '86400', 'actions=', 'restart/5000/restart/30000/restart/60000')
    Say "registered the $Name service ($startType): $binPath"

    Add-FirewallRules $verified
    if ($SasPolicy) { Set-SasPolicy } else { Restore-SasPolicy }
    Remove-KeyIfEmpty $SetupKey | Out-Null

    if (-not $NoStart -and $startType -ne 'Disabled') {
        Start-Service -Name $Name
        Say "started the $Name service"
    }
}

# Review of #107 (item 5): whether the install in $Dir is the one in use,
# so the one the service, the event source, the policy record and the
# settings (the password too) are for. Another install has them when the
# service runs another exe (Setup run again into another folder, or a
# service registered by hand), or, with no service, when Setup's uninstall
# entry names another folder. $null when it is this one, else what says it
# is not.
function Get-OtherInstall([string]$Dir, [string]$Exe) {
    $svc = Get-HostService
    if ($svc) {
        if ([string]::Equals((Get-ServiceExe $svc.PathName), $Exe, [StringComparison]::OrdinalIgnoreCase)) { return $null }
        return "the $Name service runs $($svc.PathName)"
    }
    $k = Get-Item -LiteralPath $UninstallKey -ErrorAction SilentlyContinue
    $app = if ($k) { $k.GetValue('Inno Setup: App Path', $null) } else { $null }
    if (-not $app) { return $null }
    $app = [IO.Path]::GetFullPath($app).TrimEnd('\')
    if ([string]::Equals($app, $Dir, [StringComparison]::OrdinalIgnoreCase)) { return $null }
    return "Setup last installed into $app"
}

function Invoke-Uninstall([string]$Dir) {
    $exe = Join-Path $Dir $ExeName
    $other = Get-OtherInstall $Dir $exe
    # Review of #107 (round 2, item 5): the Send to shortcuts first, so that
    # when one of this exe's cannot be deleted the host still runs as before.
    Remove-SendToShortcuts $exe
    # Review of #107 (item 6): then the service, so that when it cannot be
    # stopped or removed nothing else has changed yet (but the Send to
    # shortcuts); Uninstall then stops before it deletes any file.
    if ($null -eq $other) {
        if (Remove-HostService) { Say "removed the $Name service" } else { Say "no $Name service" }
    }
    Remove-FirewallRules $exe
    if ($null -ne $other) {
        Say "kept the $Name service, the event source, $SasValue and the settings ($SettingsKey, $LedgerKey): another install has them ($other, not $Dir)"
        return
    }
    Unregister-EventSource
    Restore-SasPolicy
    if ($KeepSettings) {
        Remove-KeyIfEmpty $SetupKey | Out-Null
        Say "kept the settings ($SettingsKey, $LedgerKey)"
    } else {
        foreach ($k in $SettingsKey, $LedgerKey) {
            if (Test-Path -LiteralPath $k) {
                Remove-Item -LiteralPath $k -Recurse -Force
                Say "removed $k"
            }
        }
        if (Remove-KeyIfEmpty $VendorKey) { Say "removed $VendorKey" }
    }
}

try {
    Assert-Admin
    $dir = [IO.Path]::GetFullPath($Folder).TrimEnd('\')
    if ($CheckExe) { $CheckExe = (Resolve-Path -LiteralPath $CheckExe).Path }
    if ($Backup) { $Backup = [IO.Path]::GetFullPath($Backup).TrimEnd('\') }
    switch ($PSCmdlet.ParameterSetName) {
        'Prepare' { Invoke-Prepare $dir }
        'Install' { Invoke-Install $dir }
        'Uninstall' { Invoke-Uninstall $dir }
        'Restore' { Invoke-Restore $dir }
    }
    Say 'done'
    exit 0
} catch {
    Say "error: $($_.Exception.Message)"
    exit 1
}
