<#
.SYNOPSIS
  Who may change what an elevated jlsmooth script reads, runs or writes.
  Dot-sourced by jlsmooth.ps1, jlsmooth-run.ps1 and jlsmooth-outage.ps1;
  it has no parameters and does nothing on its own.

.DESCRIPTION
  An elevated process must not read, run or write anything that someone
  outside SYSTEM, Administrators and TrustedInstaller could change or swap
  (a changed script runs elevated; a swapped folder sends the writes
  elsewhere). These functions find such paths and make folders that only
  admins can change:

    Get-JlsWriteProblems    owners and access rules on a path and every
                            folder above it that let others change it, and
                            a junction or link at the path or above it
    Get-JlsReparseOnPath    a junction or link at a path or in any folder
                            above it, up to the drive root
    Assert-JlsNoReparse     throws for one (before an owner or rule change)
    Get-JlsPathProblems     the same for many files and folders, no repeats;
                            a missing path is a problem
    Get-JlsBelowProblems    the same for each file or folder between an
                            admin-only base folder and a path in it, and a
                            junction or link anywhere on the way (also at
                            the base or above it)
    Get-JlsInheritProblems  rules on a folder that would let others change
                            what is made in it later (inherit only)
    Get-JlsReadProblems     rules that let others read a file or folder, or
                            what is made in a folder later (inherit only)
    Get-JlsReadInside       the same for a folder and everything in it
    Write-JlsFile           a whole file at once, through a new tmp file of
                            its own; with -Base, the file and its tmp file
                            are checked (Get-JlsBelowProblems) before each
                            step
    Read-JlsDataFile        the bytes of a file an elevated process reads
                            only as data from a folder others may change
                            (the probe's run folder): every name below an
                            admin-only base opened relative to the folder
                            above it, no junction or link followed, the
                            bytes read from the handle that was checked, up
                            to a size limit
    Add-JlsCompiledType     Add-Type; elevated, only in a folder only admins
                            can change, in a new folder there with its own
                            protected rules (New-JlsBuildFolder; %TMP%,
                            %TEMP%, %LIB% and the current folder point there
                            while it compiles)
    Initialize-JlsNative    compiles the C# behind Read-JlsDataFile and
                            New-JlsAdminFolder (Add-JlsCompiledType)
    Get-JlsRunNameProblems  whether -Run names one plain folder right under
                            -Root that is not a runner folder
    Test-JlsFullToken       whether Windows runs an account elevated even at
                            run level Limited (UAC off, or the built-in
                            Administrator without FilterAdministratorToken)
    New-JlsRunFolders       <Root>\<Run>-runner (the runner's own files; the
                            probe may only read) and <Root>\<Run> (the
                            probe's results: Modify for a probe with a
                            filtered token, admins only for an elevated one);
                            checks the name and what is there already before
                            it makes anything or changes any permission
    Initialize-JlsAdminOutput  the output folders and files of an elevated
                            probe, only under an admin-only root, and what an
                            old run folder holds already
    Set-JlsAdminOwner       owner Administrators instead of the current user

  Every change of an owner or rule (Set-JlsAdminOwner, Add-JlsAce) and
  every folder New-JlsAdminFolder makes first refuses a junction or link
  at the path or in any folder above it, up to the drive root: Windows
  follows them, so the change would land somewhere nobody checked. A new
  folder (New-JlsAdminFolder, New-JlsBuildFolder) is owned by
  Administrators and has its own protected rules ($JlsAdminDirSddl) from
  the moment it is made: no rule of the folder above applies to it or to
  what is made in it. A folder these scripts write into is also a problem
  when one of its rules would give others write access to what is made in
  it, also a rule that does not apply to the folder itself (inherit only;
  Get-JlsInheritProblems, from Get-JlsPathProblems -Dirs and
  Get-JlsBelowProblems). Read is checked the same way where the runner
  and an elevated probe write: an old run or runner folder, everything in
  it, and each output folder and file there already, with the rules each
  folder would pass on to what is made in it (Get-JlsReadInside,
  Get-JlsReadProblems): screenshots, logs and arguments stay unreadable to
  others, also in a folder made by an older version or changed since.

  Paths come from the arguments, $PSScriptRoot and $PSHOME, never from an
  environment variable: an elevated process may inherit the user's
  environment (SystemRoot, TEMP, PSModulePath ...), which the user can set.

  Rights are FileSystemRights bits: 0x2 write / create files, 0x4 append /
  create folders, 0x40 delete child, 0x10000 delete, 0x40000 change
  permissions, 0x80000 take ownership, 0x10000000 generic all, 0x40000000
  generic write.
#>

# SYSTEM, Administrators, TrustedInstaller.
$JlsTrustedSids = @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')
$JlsAdminsSid = 'S-1-5-32-544'
# OWNER RIGHTS: an ACE for it replaces the rights an owner gets implicitly
# (read and change permissions), so owning a file is not enough to change
# who may write it.
$JlsOwnerRightsSid = 'S-1-3-4'
# The rules of every folder the elevated scripts make (New-JlsAdminFolder,
# New-JlsBuildFolder): owner Administrators; protected, so no rule of the
# folder above is inherited; SYSTEM and Administrators full control and the
# OWNER RIGHTS read rule, each for the folder, its subfolders and files.
# Nobody else may read: the probe account gets its own rules where it needs
# them (New-JlsRunFolders). JlsGuard.Native CreateAdminDir uses the same
# string (a test compares the two).
$JlsAdminDirSddl = 'O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;S-1-3-4)'

# Where calibration puts Edge's profiles in a run folder, a new folder each
# time (<Run>\calib-edge\<time>-<hex>). The probe never writes into an old
# one, and Edge sets the rules of what it writes there itself (in a new run
# too), so read checks look at calib-edge itself (what a new profile folder
# gets from it), not into old profiles.
$JlsEdgeProfiles = 'calib-edge'

# What an elevated probe reads besides its arguments (next to jlsmooth.ps1).
$JlsProbeFiles = @('jlsmooth.ps1', 'jlsmooth-guard.ps1', 'JlSmooth.cs', 'golden.json', 'jlsmooth-page.html')

function Test-JlsElevated {
    return ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

# Whether one access rule lets someone outside $JlsTrustedSids change what
# runs from a path. Kind: 'file' (the program), 'dir' (its folder: new
# files there could be loaded), 'parent' (a folder further up: deleting or
# renaming a child would swap the path), 'root' (the drive root, where
# Windows lets users create folders; only deleting children counts).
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

# The owner and access rules of one file or folder (not the folders above
# it) that let someone outside $JlsTrustedSids change it; one line per
# problem. -Owner: an owner that is fine too where an OWNER RIGHTS rule
# applies (it takes away the owner's implicit right to change permissions);
# an elevated process may own its new files as the user.
function Get-JlsAclProblems {
    param([Parameter(Mandatory = $true)][string]$Path, [ValidateSet('file', 'dir', 'parent', 'root')][string]$Kind = 'file', [string]$Owner = '')
    $sidType = [System.Security.Principal.SecurityIdentifier]
    $acl = Get-Acl -LiteralPath $Path
    $rules = @($acl.GetAccessRules($true, $true, $sidType))
    $o = $acl.GetOwner($sidType).Value
    if ($JlsTrustedSids -notcontains $o) {
        $ownerRights = @($rules | Where-Object { $_.IdentityReference.Value -eq $JlsOwnerRightsSid -and $_.AccessControlType -eq 'Allow' -and (([int]$_.PropagationFlags -band 2) -eq 0) })
        if (-not ($Owner -and $o -eq $Owner -and $ownerRights.Count -gt 0)) { $Path + ': owner ' + $o }
    }
    foreach ($r in $rules) {
        $io = (([int]$r.PropagationFlags -band 2) -ne 0)
        if (Test-JlsAce -Sid $r.IdentityReference.Value -Rights ([int]$r.FileSystemRights) -Allow ($r.AccessControlType -eq 'Allow') -InheritOnly $io -Kind $Kind) {
            $Path + ': ' + $r.IdentityReference.Value + ' ' + $r.FileSystemRights
        }
    }
}

# Rules on a folder that would give someone outside $JlsTrustedSids write
# access to what is made in it later: inheritable rules that apply only to
# what is made in it (inherit only), which Test-JlsAce skips since they do
# not apply to the folder itself; one line per problem. (An inheritable
# rule that applies to the folder too is found by Get-JlsAclProblems.)
# CREATOR OWNER counts: it becomes a rule for whoever makes something
# there.
function Get-JlsInheritProblems {
    param([Parameter(Mandatory = $true)][string]$Path)
    $sidType = [System.Security.Principal.SecurityIdentifier]
    foreach ($r in @((Get-Acl -LiteralPath $Path).GetAccessRules($true, $true, $sidType))) {
        if ([int]$r.InheritanceFlags -eq 0 -or ([int]$r.PropagationFlags -band 2) -eq 0) { continue }
        if (Test-JlsAce -Sid $r.IdentityReference.Value -Rights ([int]$r.FileSystemRights) -Allow ($r.AccessControlType -eq 'Allow') -InheritOnly $false -Kind dir) {
            $Path + ': ' + $r.IdentityReference.Value + ' ' + $r.FileSystemRights + ' on what is made in it'
        }
    }
}

# Rules that let someone other than SYSTEM, Administrators,
# TrustedInstaller, OWNER RIGHTS or the SIDs in -Allow read a file or folder
# or list what is in it (ReadData/ListDirectory, GENERIC_READ, GENERIC_ALL),
# as '<path>: <sid> <rights>'. On a folder that includes what is made in it
# later: an inheritable rule counts also when it applies only to what is
# made there (inherit only; the line then ends in 'on what is made in it'),
# so a new file or folder there cannot get such a rule. CREATOR OWNER
# counts as others (it becomes a rule for whoever makes something there).
function Get-JlsReadProblems {
    param([Parameter(Mandatory = $true)][string]$Path, [string[]]$Allow = @())
    $sidType = [System.Security.Principal.SecurityIdentifier]
    $ok = @($JlsTrustedSids) + @($JlsOwnerRightsSid) + @($Allow)
    $out = New-Object System.Collections.Generic.List[string]
    foreach ($r in (Get-Acl -LiteralPath $Path).GetAccessRules($true, $true, $sidType)) {
        if ($r.AccessControlType -ne 'Allow') { continue }
        $io = (([int]$r.PropagationFlags -band 2) -ne 0)
        if ($io -and [int]$r.InheritanceFlags -eq 0) { continue }
        if ($ok -contains $r.IdentityReference.Value) { continue }
        if (([int]$r.FileSystemRights -band 0x90000001) -eq 0) { continue }
        $out.Add($Path + ': ' + $r.IdentityReference.Value + ' ' + [string]$r.FileSystemRights + $(if ($io) { ' on what is made in it' } else { '' }))
    }
    return $out.ToArray()
}

# Owners and access rules on a file (or, with -Kind dir, a folder) and
# every folder above it that let someone outside $JlsTrustedSids change it,
# and a junction or link at the path or above it (Get-JlsReparseOnPath: the
# rules read would be those of wherever it points); one line per problem.
function Get-JlsWriteProblems {
    param([Parameter(Mandatory = $true)][string]$Path, [ValidateSet('file', 'dir')][string]$Kind = 'file')
    Get-JlsReparseOnPath -Path $Path
    $p = [System.IO.Path]::GetFullPath($Path)
    $level = $Kind
    while ($p) {
        $up = [System.IO.Path]::GetDirectoryName($p)
        $k = $(if (-not $up) { 'root' } else { $level })
        Get-JlsAclProblems -Path $p -Kind $k
        $level = $(if ($level -eq 'file') { 'dir' } else { 'parent' })
        $p = $up
    }
}

# Get-JlsWriteProblems for files and folders, and for each folder
# Get-JlsInheritProblems (these are folders the scripts write into), one
# line per problem, no repeats; a path that does not exist is a problem
# too.
function Get-JlsPathProblems {
    param([string[]]$Files = @(), [string[]]$Dirs = @())
    $all = New-Object System.Collections.Generic.List[string]
    foreach ($pair in @(@($Files, 'file', 'Leaf'), @($Dirs, 'dir', 'Container'))) {
        foreach ($f in @($pair[0])) {
            if (-not $f) { continue }
            if (-not (Test-Path -LiteralPath $f -PathType $pair[2])) { $l = $f + ': missing'; if (-not $all.Contains($l)) { $all.Add($l) }; continue }
            foreach ($l in @(Get-JlsWriteProblems -Path $f -Kind $pair[1])) { if (-not $all.Contains($l)) { $all.Add($l) } }
            if ($pair[1] -eq 'dir') { foreach ($l in @(Get-JlsInheritProblems -Path ([System.IO.Path]::GetFullPath($f)))) { if (-not $all.Contains($l)) { $all.Add($l) } } }
        }
    }
    return $all.ToArray()
}

# What an elevated jlsmooth-run.ps1 relies on: the scripts it runs and the
# root folder it writes the run into, with every folder above them.
function Get-JlsRunnerProblems {
    param([Parameter(Mandatory = $true)][string[]]$Scripts, [Parameter(Mandatory = $true)][string]$Root)
    return (Get-JlsPathProblems -Files $Scripts -Dirs @($Root))
}

function Test-JlsReparse([string]$Path) {
    return (([int](Get-Item -LiteralPath $Path -Force).Attributes -band [int][System.IO.FileAttributes]::ReparsePoint) -ne 0)
}

# The attributes of a path itself (a junction or link is not followed);
# $null when nothing is there.
function Get-JlsItemAttributes([string]$Path) {
    try { return [System.IO.File]::GetAttributes($Path) }
    catch {
        $e = $_.Exception
        while ($e -is [System.Management.Automation.MethodInvocationException] -and $e.InnerException) { $e = $e.InnerException }
        if ($e -is [System.IO.FileNotFoundException] -or $e -is [System.IO.DirectoryNotFoundException]) { return $null }
        throw
    }
}

# A junction or link at a path or in any folder above it, up to the drive
# root (C:\ itself included), as far as they exist; one line each. Nothing is
# followed.
function Get-JlsReparseOnPath {
    param([Parameter(Mandatory = $true)][string]$Path)
    $p = [System.IO.Path]::GetFullPath($Path)
    if ($p.Length -gt 3) { $p = $p.TrimEnd('\') }
    while ($p) {
        $a = $null
        try { $a = Get-JlsItemAttributes $p } catch { $p + ': ' + $_.Exception.Message }
        if ($null -ne $a -and ([int]$a -band [int][System.IO.FileAttributes]::ReparsePoint) -ne 0) { $p + ': junction or link' }
        $p = [System.IO.Path]::GetDirectoryName($p)
    }
}

# Throws when there is a junction or link at a path or above it (before an
# owner or rule change, or a new folder: Windows would follow it).
function Assert-JlsNoReparse {
    param([Parameter(Mandatory = $true)][string]$Path)
    $l = @(Get-JlsReparseOnPath -Path $Path)
    if ($l.Count -gt 0) { throw ($l -join '; ') }
}

# The C# behind Read-JlsDataFile and New-JlsAdminFolder (Initialize-JlsNative
# compiles it).
#   Read: the base folder is opened as itself (a junction or link there is
#     refused, not followed); each name below it is opened relative to the
#     handle of the folder above it (NtCreateFile with a root directory and
#     FILE_OPEN_REPARSE_POINT: nothing is looked up by full path again, and
#     a junction or link is opened as itself and refused). The folders stay
#     open without delete sharing until the read is done (they cannot be
#     renamed or deleted meanwhile). The file must be a plain file with one
#     name (no hard link), at most maxBytes long, and its final path must be
#     the base's final path plus the names; then it is read from that same
#     handle, at most maxBytes (more is refused).
#   CreateAdminDir: a new folder (never one that is there already) with
#     owner Administrators from the start; its rules come from the folder
#     above it as usual.
$JlsNativeSource = @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace JlsGuard
{
    public static class Native
    {
        const uint ReadData = 0x1, ReadAttributes = 0x80, Synchronize = 0x100000;
        const uint ShareRead = 1, ShareWrite = 2;
        const uint FileOpen = 1, OpenReparsePoint = 0x00200000, SynchronousIoNonAlert = 0x20, ObjCaseInsensitive = 0x40;
        const uint OpenExisting = 3, FlagBackupSemantics = 0x02000000, FlagOpenReparsePoint = 0x00200000;
        const uint AttrDirectory = 0x10, AttrReparse = 0x400;

        [StructLayout(LayoutKind.Sequential)]
        struct UnicodeString { public ushort Length; public ushort MaximumLength; public IntPtr Buffer; }
        [StructLayout(LayoutKind.Sequential)]
        struct ObjectAttributes { public int Length; public IntPtr RootDirectory; public IntPtr ObjectName; public uint Attributes; public IntPtr SecurityDescriptor; public IntPtr SecurityQualityOfService; }
        [StructLayout(LayoutKind.Sequential)]
        struct IoStatusBlock { public IntPtr Status; public IntPtr Information; }
        [StructLayout(LayoutKind.Sequential)]
        struct HandleInfo
        {
            public uint Attributes;
            public uint CreatedLow, CreatedHigh, AccessedLow, AccessedHigh, WrittenLow, WrittenHigh;
            public uint Volume, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
        }
        [StructLayout(LayoutKind.Sequential)]
        struct SecurityAttributes { public int Length; public IntPtr Descriptor; public int Inherit; }

        [DllImport("ntdll.dll")]
        static extern int NtCreateFile(out SafeFileHandle handle, uint access, ref ObjectAttributes attributes, out IoStatusBlock status,
            IntPtr allocationSize, uint fileAttributes, uint share, uint disposition, uint options, IntPtr ea, uint eaLength);
        [DllImport("ntdll.dll")]
        static extern int RtlNtStatusToDosError(int status);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool GetFileInformationByHandle(SafeFileHandle handle, out HandleInfo info);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern uint GetFinalPathNameByHandleW(SafeFileHandle handle, StringBuilder path, uint size, uint flags);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool CreateDirectoryW(string path, ref SecurityAttributes security);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool ConvertStringSecurityDescriptorToSecurityDescriptorW(string sddl, uint revision, out IntPtr descriptor, IntPtr size);
        [DllImport("kernel32.dll")]
        static extern IntPtr LocalFree(IntPtr p);

        static string Text(int win32) { return new Win32Exception(win32).Message; }

        static HandleInfo Info(SafeFileHandle h, string path)
        {
            HandleInfo i;
            if (!GetFileInformationByHandle(h, out i)) throw new IOException(path + ": " + Text(Marshal.GetLastWin32Error()));
            return i;
        }

        static string FinalPath(SafeFileHandle h, string path)
        {
            StringBuilder sb = new StringBuilder(1024);
            uint n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0);
            if (n >= sb.Capacity) { sb = new StringBuilder((int)n + 1); n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0); }
            if (n == 0 || n >= sb.Capacity) throw new IOException(path + ": " + Text(Marshal.GetLastWin32Error()));
            return sb.ToString(0, (int)n);
        }

        // One name below an open folder, relative to its handle; a junction
        // or link is opened as itself.
        static SafeFileHandle OpenBelow(SafeFileHandle parent, string name, string path)
        {
            IntPtr text = Marshal.StringToHGlobalUni(name);
            IntPtr us = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(UnicodeString)));
            bool added = false;
            try
            {
                parent.DangerousAddRef(ref added);
                UnicodeString u = new UnicodeString();
                u.Length = (ushort)(name.Length * 2);
                u.MaximumLength = (ushort)(name.Length * 2 + 2);
                u.Buffer = text;
                Marshal.StructureToPtr(u, us, false);
                ObjectAttributes oa = new ObjectAttributes();
                oa.Length = Marshal.SizeOf(typeof(ObjectAttributes));
                oa.RootDirectory = parent.DangerousGetHandle();
                oa.ObjectName = us;
                oa.Attributes = ObjCaseInsensitive;
                SafeFileHandle h;
                IoStatusBlock io;
                int st = NtCreateFile(out h, ReadData | ReadAttributes | Synchronize, ref oa, out io, IntPtr.Zero, 0,
                    ShareRead | ShareWrite, FileOpen, OpenReparsePoint | SynchronousIoNonAlert, IntPtr.Zero, 0);
                if (st < 0)
                {
                    if (h != null) h.Dispose();
                    uint s = unchecked((uint)st);
                    if (s == 0xC0000034 || s == 0xC000003A) throw new FileNotFoundException(path + ": missing");
                    throw new IOException(path + ": " + Text(RtlNtStatusToDosError(st)));
                }
                return h;
            }
            finally
            {
                if (added) parent.DangerousRelease();
                Marshal.FreeHGlobal(us);
                Marshal.FreeHGlobal(text);
            }
        }

        public static byte[] Read(string basePath, string[] names, int maxBytes)
        {
            if (names == null || names.Length == 0) throw new IOException(basePath + ": no file named below it");
            List<SafeFileHandle> held = new List<SafeFileHandle>();
            try
            {
                string p = basePath.TrimEnd('\\');
                SafeFileHandle cur = CreateFileW(basePath, ReadData | ReadAttributes | Synchronize, ShareRead | ShareWrite, IntPtr.Zero, OpenExisting,
                    FlagBackupSemantics | FlagOpenReparsePoint, IntPtr.Zero);
                if (cur.IsInvalid)
                {
                    int e = Marshal.GetLastWin32Error();
                    cur.Dispose();
                    if (e == 2 || e == 3) throw new FileNotFoundException(p + ": missing");
                    throw new IOException(p + ": " + Text(e));
                }
                held.Add(cur);
                HandleInfo fi = Info(cur, p);
                if ((fi.Attributes & AttrReparse) != 0) throw new IOException(p + ": junction or link");
                if ((fi.Attributes & AttrDirectory) == 0) throw new IOException(p + ": not a folder");
                string want = FinalPath(cur, p).TrimEnd('\\') + "\\" + string.Join("\\", names);
                for (int i = 0; i < names.Length; i++)
                {
                    p = p + "\\" + names[i];
                    cur = OpenBelow(cur, names[i], p);
                    held.Add(cur);
                    fi = Info(cur, p);
                    if ((fi.Attributes & AttrReparse) != 0) throw new IOException(p + ": junction or link");
                    bool dir = (fi.Attributes & AttrDirectory) != 0;
                    if (i < names.Length - 1) { if (!dir) throw new IOException(p + ": not a folder"); continue; }
                    if (dir) throw new IOException(p + ": a folder, not a file");
                }
                if (fi.Links != 1) throw new IOException(p + ": has another name (a hard link)");
                long size = ((long)fi.SizeHigh << 32) | fi.SizeLow;
                if (size > maxBytes) throw new IOException(p + ": over " + maxBytes + " bytes");
                string got = FinalPath(cur, p);
                if (!string.Equals(got, want, StringComparison.OrdinalIgnoreCase)) throw new IOException(p + ": opened as " + got);
                MemoryStream ms = new MemoryStream();
                using (FileStream fs = new FileStream(cur, FileAccess.Read, 1, false))
                {
                    byte[] chunk = new byte[65536];
                    int r;
                    while ((r = fs.Read(chunk, 0, chunk.Length)) > 0)
                    {
                        if (ms.Length + r > maxBytes) throw new IOException(p + ": over " + maxBytes + " bytes");
                        ms.Write(chunk, 0, r);
                    }
                }
                return ms.ToArray();
            }
            finally { foreach (SafeFileHandle h in held) h.Dispose(); }
        }

        // Owner Administrators and the protected rules of $JlsAdminDirSddl
        // (jlsmooth-guard.ps1) from the moment the folder is made; fails
        // when something is there already.
        public static void CreateAdminDir(string path)
        {
            IntPtr sd;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW("O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;S-1-3-4)", 1, out sd, IntPtr.Zero)) throw new IOException(path + ": " + Text(Marshal.GetLastWin32Error()));
            try
            {
                SecurityAttributes sa = new SecurityAttributes();
                sa.Length = Marshal.SizeOf(typeof(SecurityAttributes));
                sa.Descriptor = sd;
                sa.Inherit = 0;
                if (!CreateDirectoryW(path, ref sa)) throw new IOException(path + ": " + Text(Marshal.GetLastWin32Error()));
            }
            finally { LocalFree(sd); }
        }
    }
}
'@

# A new folder in -Dir for one Add-JlsCompiledType run
# (jlsmooth-build-<guid>), with owner Administrators and the protected rules
# of $JlsAdminDirSddl from the moment it is made: what the compiler writes
# there gets no rule of -Dir. Checked after it is made (a plain folder,
# owner Administrators, protected, no rule that lets others change it or
# what is made in it); returns its path. Works before Initialize-JlsNative
# (it compiles in one).
function New-JlsBuildFolder {
    param([Parameter(Mandatory = $true)][string]$Dir)
    $p = Join-Path $Dir ('jlsmooth-build-' + [guid]::NewGuid().ToString('N'))
    $sec = New-Object System.Security.AccessControl.DirectorySecurity
    $sec.SetSecurityDescriptorSddlForm($JlsAdminDirSddl)
    [void][System.IO.Directory]::CreateDirectory($p, $sec)
    $acl = Get-Acl -LiteralPath $p
    $bad = @(@(Get-JlsAclProblems -Path $p -Kind dir) + @(Get-JlsInheritProblems -Path $p))
    if ((Test-JlsReparse $p) -or -not $acl.AreAccessRulesProtected -or $acl.GetOwner([System.Security.Principal.SecurityIdentifier]).Value -ne $JlsAdminsSid -or $bad.Count -gt 0) {
        throw ('the compile folder ' + $p + ' was not made admin-only: ' + $acl.Sddl)
    }
    return $p
}

# Add-Type with -TypeDefinition or -Path. Add-Type writes the C# source and
# the DLL to %TMP% and loads that DLL, and the compiler looks for references
# in the current folder and in %LIB%; all of them are open to every program
# of the user. Elevated, it compiles only in -Dir, a folder only admins can
# change (checked first, with -Path; also no rule that would give others
# write access to what is made in it), in a new folder there with its own
# protected rules (New-JlsBuildFolder): %TMP%, %TEMP% and the current
# folder point there and %LIB% is cleared while it compiles; they are set
# back and the folder removed afterwards. Not elevated and without -Dir: a
# plain Add-Type.
function Add-JlsCompiledType {
    param([string]$Dir = '', [string]$Path = '', [string]$TypeDefinition = '', [string[]]$ReferencedAssemblies = @())
    if (-not $Dir -and (Test-JlsElevated)) { throw 'elevated, Add-Type compiles only in a folder only admins can change (-Dir / -TempDir)' }
    $a = @{}
    if ($Path) { $a['Path'] = $Path } else { $a['TypeDefinition'] = $TypeDefinition }
    if ($ReferencedAssemblies.Count -gt 0) { $a['ReferencedAssemblies'] = $ReferencedAssemblies }
    if (-not $Dir) { Add-Type @a; return }
    $bad = @(Get-JlsPathProblems -Dirs @($Dir))
    if ($bad.Count -gt 0) { throw ('others can change ' + $Dir + ', where Add-Type would compile: ' + ($bad -join '; ')) }
    if ($Path) {
        $bad = @(Get-JlsPathProblems -Files @($Path))
        if ($bad.Count -gt 0) { throw ('others can change ' + $Path + ', which Add-Type would compile: ' + ($bad -join '; ')) }
    }
    $build = New-JlsBuildFolder -Dir $Dir
    $saved = @($env:TMP, $env:TEMP, $env:LIB, [Environment]::CurrentDirectory)
    try {
        $env:TMP = $build
        $env:TEMP = $build
        $env:LIB = $null
        [Environment]::CurrentDirectory = $build
        Add-Type @a
    }
    finally {
        $env:TMP = $saved[0]
        $env:TEMP = $saved[1]
        $env:LIB = $saved[2]
        [Environment]::CurrentDirectory = $saved[3]
        # Only the compiler wrote there (admins only); left in place when it
        # cannot be removed (a link in it would be removed, not followed).
        try { [System.IO.Directory]::Delete($build, $true) }
        catch { Write-Verbose ('compile folder left: ' + $build + ': ' + $_.Exception.Message) }
    }
}

# Compiles $JlsNativeSource once per process (Add-JlsCompiledType: elevated,
# only in -TempDir, a folder only admins can change).
function Initialize-JlsNative {
    param([string]$TempDir = '')
    if ('JlsGuard.Native' -as [type]) { return }
    Add-JlsCompiledType -Dir $TempDir -TypeDefinition $JlsNativeSource
}

function Get-JlsInnerException($e) {
    while ($e -is [System.Management.Automation.MethodInvocationException] -and $e.InnerException) { $e = $e.InnerException }
    return $e
}

# The bytes of a file an elevated process reads only as data from a folder
# others may change (the probe's run folder). -Base is a folder the caller
# trusts (the elevated runner: its admin-only -Root; by default the file's
# own folder): a junction or link at it or above it is refused
# (Get-JlsReparseOnPath). Below it, every folder and the file are opened by
# name relative to the folder above (JlsGuard.Native Read): a junction or
# link is refused, never followed, a file with another name (a hard link)
# or of more than -MaxBytes is refused, and the bytes come from the handle
# that was checked. Throws why not; a missing file throws
# FileNotFoundException. Elevated, Initialize-JlsNative must have run.
function Read-JlsDataFile {
    param([Parameter(Mandatory = $true)][string]$Path, [string]$Base = '', [Parameter(Mandatory = $true)][int]$MaxBytes)
    $full = [System.IO.Path]::GetFullPath($Path)
    if (-not $Base) { $Base = [System.IO.Path]::GetDirectoryName($full) }
    $b = [System.IO.Path]::GetFullPath($Base)
    if ($b.Length -gt 3) { $b = $b.TrimEnd('\') }
    $pre = $(if ($b.EndsWith('\')) { $b } else { $b + '\' })
    if ($full.Length -le $pre.Length -or -not $full.StartsWith($pre, [System.StringComparison]::OrdinalIgnoreCase)) { throw ($Path + ': not under ' + $Base) }
    $names = $full.Substring($pre.Length).Split('\')
    foreach ($n in $names) {
        if ($n -notmatch '^[^\x00-\x1f<>:"/\\|?*]+\z' -or $n -eq '.' -or $n -eq '..') { throw ($Path + ': [' + $n + '] is not a plain name') }
    }
    $up = @(Get-JlsReparseOnPath -Path $b)
    if ($up.Count -gt 0) { throw ($up -join '; ') }
    if (-not ('JlsGuard.Native' -as [type])) {
        if (Test-JlsElevated) { throw 'elevated, Read-JlsDataFile needs Initialize-JlsNative -TempDir <a folder only admins can change> first' }
        Initialize-JlsNative
    }
    try { return , ([JlsGuard.Native]::Read($b, [string[]]$names, $MaxBytes)) }
    catch { throw (Get-JlsInnerException $_.Exception) }
}

# Each file or folder from below -Base down to -Path (a file, or with
# -Kind dir a folder), as far as they exist: a junction or link on the way
# (which could send the path anywhere), or an owner or access rule that lets
# someone outside $JlsTrustedSids change one (Get-JlsAclProblems; -Owner as
# there). A junction or link at -Base or above it is a problem too; the
# owners and rules of -Base and the folders above it are not checked here
# (see Get-JlsPathProblems). Each folder on the way is also a problem when
# a rule would give others write access to what is made in it
# (Get-JlsInheritProblems). A path outside -Base is a problem. Nothing is
# followed or changed.
function Get-JlsBelowProblems {
    param([Parameter(Mandatory = $true)][string]$Base, [Parameter(Mandatory = $true)][string]$Path,
        [ValidateSet('file', 'dir')][string]$Kind = 'file', [string]$Owner = '')
    $ci = [System.StringComparison]::OrdinalIgnoreCase
    $b = [System.IO.Path]::GetFullPath($Base).TrimEnd('\')
    $full = [System.IO.Path]::GetFullPath($Path).TrimEnd('\')
    $up = @(Get-JlsReparseOnPath -Path $b)
    if ($up.Count -gt 0) { return $up }
    if ([string]::Equals($full, $b, $ci)) { return }
    if (-not $full.StartsWith($b + '\', $ci)) { return ($Path + ': not under ' + $Base) }
    $parts = $full.Substring($b.Length + 1).Split('\')
    $p = $b
    for ($i = 0; $i -lt $parts.Count; $i++) {
        $p = $p + '\' + $parts[$i]
        $k = $(if ($i -eq $parts.Count - 1) { $Kind } else { 'dir' })
        $a = $null
        try { $a = Get-JlsItemAttributes $p } catch { return ($p + ': ' + $_.Exception.Message) }
        if ($null -eq $a) { return }
        if (([int]$a -band [int][System.IO.FileAttributes]::ReparsePoint) -ne 0) { return ($p + ': junction or link') }
        $isDir = (([int]$a -band [int][System.IO.FileAttributes]::Directory) -ne 0)
        if ($k -eq 'dir' -and -not $isDir) { return ($p + ': not a folder') }
        if ($k -eq 'file' -and $isDir) { return ($p + ': a folder, not a file') }
        Get-JlsAclProblems -Path $p -Kind $k -Owner $Owner
        if ($k -eq 'dir') { Get-JlsInheritProblems -Path $p }
    }
}

# Junctions and links anywhere in a folder (none is followed); one line
# each. A folder that cannot be listed is a problem too.
function Get-JlsReparseInside([string]$Path) {
    $todo = New-Object System.Collections.Generic.Stack[string]
    $todo.Push($Path)
    while ($todo.Count -gt 0) {
        $d = $todo.Pop()
        $items = $null
        try { $items = (New-Object System.IO.DirectoryInfo($d)).GetFileSystemInfos() }
        catch { $d + ': cannot list (' + $_.Exception.Message + ')'; continue }
        foreach ($e in $items) {
            if (([int]$e.Attributes -band [int][System.IO.FileAttributes]::ReparsePoint) -ne 0) { $e.FullName + ': junction or link'; continue }
            if (([int]$e.Attributes -band [int][System.IO.FileAttributes]::Directory) -ne 0) { $todo.Push($e.FullName) }
        }
    }
}

# Get-JlsReadProblems (-Allow as there) for a folder and everything in it,
# at any depth: who may read it, and what each folder would pass on to
# what is made in it later. A junction or link is not followed and not
# checked here (Get-JlsReparseInside and Get-JlsBelowProblems report
# those). A folder that cannot be listed, or a file or folder whose rules
# cannot be read, is a problem too. -Shallow: folders whose own rules are
# checked, but not what is in them. One line per problem.
function Get-JlsReadInside {
    param([Parameter(Mandatory = $true)][string]$Path, [string[]]$Allow = @(), [string[]]$Shallow = @())
    $top = [System.IO.Path]::GetFullPath($Path)
    $skip = @($Shallow | Where-Object { $_ } | ForEach-Object { [System.IO.Path]::GetFullPath($_).TrimEnd('\') })
    try { Get-JlsReadProblems -Path $top -Allow $Allow } catch { $top + ': cannot read its rules (' + $_.Exception.Message + ')'; return }
    $todo = New-Object System.Collections.Generic.Stack[string]
    $todo.Push($top)
    while ($todo.Count -gt 0) {
        $d = $todo.Pop()
        $items = $null
        try { $items = (New-Object System.IO.DirectoryInfo($d)).GetFileSystemInfos() }
        catch { $d + ': cannot list (' + $_.Exception.Message + ')'; continue }
        foreach ($e in $items) {
            if (([int]$e.Attributes -band [int][System.IO.FileAttributes]::ReparsePoint) -ne 0) { continue }
            try { Get-JlsReadProblems -Path $e.FullName -Allow $Allow } catch { $e.FullName + ': cannot read its rules (' + $_.Exception.Message + ')'; continue }
            if (([int]$e.Attributes -band [int][System.IO.FileAttributes]::Directory) -eq 0) { continue }
            $n = $e.FullName.TrimEnd('\')
            if (@($skip | Where-Object { [string]::Equals($_, $n, [System.StringComparison]::OrdinalIgnoreCase) }).Count -eq 0) { $todo.Push($e.FullName) }
        }
    }
}

# Whether -Name is one plain name (-What, such as -Run or -Set, names it
# in the lines): 1 to 64 letters, digits, dots, dashes and underscores,
# starting with a letter or digit, not ending in a dot, not a device name
# (CON, NUL, COM1 ... also with an extension). So it holds no \, /, .. or
# colon, is not a full path and is not changed by Windows (a trailing dot
# or space, an 8.3 short name with ~). One line per problem; none when it
# is fine.
function Get-JlsNameProblems {
    param([string]$Name, [Parameter(Mandatory = $true)][string]$What)
    $w = $What + ' [' + $Name + ']'
    if ($Name -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,63}\z') { return ($w + ': use 1 to 64 letters, digits, dots, dashes or underscores, starting with a letter or digit') }
    if ($Name.EndsWith('.')) { $w + ': ends in a dot, which Windows drops' }
    if ($Name.Split('.')[0] -match '^(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])\z') { $w + ': a device name' }
}

# Whether -Path is in the folder -Dir (below it, not -Dir itself), as
# Windows resolves both: nothing when it is, else one line. Each part of
# the path below -Dir must be a plain name (not empty, . or .., no colon),
# so a \\?\ path (which Windows does not resolve) or a stream name cannot
# leave -Dir either. Nothing is looked up on disk: links are checked where
# the path is used (Get-JlsBelowProblems).
function Get-JlsOutsideProblem {
    param([Parameter(Mandatory = $true)][string]$Dir, [string]$Path)
    $full = $null
    try {
        $d = [System.IO.Path]::GetFullPath($Dir).TrimEnd('\')
        $full = [System.IO.Path]::GetFullPath($Path).TrimEnd('\')
    }
    catch { return ($Path + ': ' + $_.Exception.Message) }
    $out = ($Path + ': not in ' + $d)
    if ($full.Length -le $d.Length + 1 -or -not $full.StartsWith($d + '\', [System.StringComparison]::OrdinalIgnoreCase)) { return $out }
    foreach ($part in $full.Substring($d.Length + 1).Split('\')) {
        if ($part -eq '' -or $part -eq '.' -or $part -eq '..' -or $part.Contains(':')) { return $out }
    }
}

# Whether -Run names one plain folder right under -Root, as is, that is not
# a runner folder: one plain name (Get-JlsNameProblems), not ending in
# -runner (any case). So it cannot leave -Root or meet the runner folder of
# another run. One line per problem; none when it is fine.
function Get-JlsRunNameProblems {
    param([Parameter(Mandatory = $true)][string]$Root, [string]$Run)
    $what = '-Run [' + $Run + ']'
    $bad = New-Object System.Collections.Generic.List[string]
    foreach ($l in @(Get-JlsNameProblems -Name $Run -What '-Run')) { $bad.Add($l) }
    if ($bad.Count -gt 0 -and $Run -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,63}\z') { return $bad.ToArray() }
    if ($Run -match '-runner\z') { $bad.Add($what + ': ends in -runner, the name of a runner folder') }
    if ($bad.Count -gt 0) { return $bad.ToArray() }
    $ci = [System.StringComparison]::OrdinalIgnoreCase
    try {
        $r = [System.IO.Path]::GetFullPath($Root).TrimEnd('\')
        foreach ($leaf in @($Run, ($Run + '-runner'))) {
            $full = [System.IO.Path]::GetFullPath([System.IO.Path]::Combine($Root, $leaf))
            $up = [System.IO.Path]::GetDirectoryName($full)
            if (-not $up -or -not [string]::Equals($up.TrimEnd('\'), $r, $ci) -or -not [string]::Equals([System.IO.Path]::GetFileName($full), $leaf, [System.StringComparison]::Ordinal)) {
                $bad.Add($what + ': ' + $full + ' is not the folder ' + $leaf + ' right under ' + $Root)
            }
        }
    }
    catch { $bad.Add($what + ': ' + $_.Exception.Message) }
    return $bad.ToArray()
}

# Whether Windows gives an account its full (elevated) token even for a
# task with run level Limited. Admin: the account is in Administrators. Lua:
# EnableLUA ($null when the value is missing: UAC on). Fat:
# FilterAdministratorToken ($null when missing: off). Rid500: the built-in
# Administrator. UAC off: every admin runs elevated. UAC on: only the
# built-in Administrator, unless FilterAdministratorToken is 1.
function Test-JlsFullToken {
    param($Admin, $Lua, $Fat, $Rid500)
    if (-not $Admin) { return $false }
    $uacOn = ($null -eq $Lua) -or ([int]$Lua -ne 0)
    $filter = ($null -ne $Fat) -and ([int]$Fat -eq 1)
    return ((-not $uacOn) -or ([bool]$Rid500 -and -not $filter))
}

# Test-JlsFullToken for the account this process runs as (an elevated
# runner asks this about the probe, which runs as the same account).
function Test-JlsFullTokenAccount {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    $admin = $id.Groups -contains (New-Object System.Security.Principal.SecurityIdentifier($JlsAdminsSid))
    $pol = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System' -ErrorAction SilentlyContinue
    $lua = $null; $fat = $null
    if ($pol) { $lua = $pol.EnableLUA; $fat = $pol.FilterAdministratorToken }
    return (Test-JlsFullToken -Admin $admin -Lua $lua -Fat $fat -Rid500 ($id.User.Value -like 'S-1-5-21-*-500'))
}

# The probe's exit code from the text of its done file: 0, 1 or 2; 2 for
# anything else (the file is only data to the runner).
function Read-JlsExitCode {
    param([string]$Text)
    $n = 0
    if ([int]::TryParse(([string]$Text).Trim(), [System.Globalization.NumberStyles]::None, [System.Globalization.CultureInfo]::InvariantCulture, [ref]$n) -and $n -ge 0 -and $n -le 4) { return $n }
    return 2
}

# An elevated admin's new files may be owned by the user (policy "Default
# owner for objects created by members of the Administrators group"); then
# a process of the same user with a filtered token could change their
# permissions. Makes Administrators the owner of such a path.
function Set-JlsAdminOwner {
    param([Parameter(Mandatory = $true)][string]$Path)
    Assert-JlsNoReparse -Path $Path
    $sidType = [System.Security.Principal.SecurityIdentifier]
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $item = Get-Item -LiteralPath $Path -Force
    $owner = $item.GetAccessControl([System.Security.AccessControl.AccessControlSections]::Owner).GetOwner($sidType).Value
    if ($JlsTrustedSids -contains $owner) { return }
    if ($owner -ne $me) { throw ($Path + ' is owned by ' + $owner) }
    $sec = $(if ($item.PSIsContainer) { New-Object System.Security.AccessControl.DirectorySecurity } else { New-Object System.Security.AccessControl.FileSecurity })
    $sec.SetOwner((New-Object System.Security.Principal.SecurityIdentifier($JlsAdminsSid)))
    $item.SetAccessControl($sec)
}

# Whether a folder has an explicit allow rule (this folder, subfolders and
# files) with exactly these rights.
function Test-JlsHasAce {
    param([Parameter(Mandatory = $true)][string]$Path, [Parameter(Mandatory = $true)][string]$Sid, [Parameter(Mandatory = $true)][int]$Rights)
    $sidType = [System.Security.Principal.SecurityIdentifier]
    $inh = [System.Security.AccessControl.InheritanceFlags]'ContainerInherit, ObjectInherit'
    $acl = (Get-Item -LiteralPath $Path -Force).GetAccessControl([System.Security.AccessControl.AccessControlSections]::Access)
    foreach ($r in $acl.GetAccessRules($true, $false, $sidType)) {
        if ($r.IdentityReference.Value -eq $Sid -and $r.AccessControlType -eq 'Allow' -and [int]$r.FileSystemRights -eq $Rights -and $r.InheritanceFlags -eq $inh -and [int]$r.PropagationFlags -eq 0) { return $true }
    }
    return $false
}

# Adds an allow rule (this folder, subfolders and files) unless the same
# explicit rule is there already.
function Add-JlsAce {
    param([Parameter(Mandatory = $true)][string]$Path, [Parameter(Mandatory = $true)][string]$Sid, [Parameter(Mandatory = $true)][int]$Rights)
    Assert-JlsNoReparse -Path $Path
    if (Test-JlsHasAce -Path $Path -Sid $Sid -Rights $Rights) { return }
    $inh = [System.Security.AccessControl.InheritanceFlags]'ContainerInherit, ObjectInherit'
    $dir = Get-Item -LiteralPath $Path -Force
    $acl = $dir.GetAccessControl([System.Security.AccessControl.AccessControlSections]::Access)
    $rule = New-Object System.Security.AccessControl.FileSystemAccessRule((New-Object System.Security.Principal.SecurityIdentifier($Sid)), ([System.Security.AccessControl.FileSystemRights]$Rights), $inh, 'None', 'Allow')
    $acl.AddAccessRule($rule)
    $dir.SetAccessControl($acl)
}

# A folder under an admin-only parent: made if missing (owner Administrators
# and the protected rules of $JlsAdminDirSddl from the start,
# JlsGuard.Native CreateAdminDir, so the user never owns it, not even for a
# moment, and no rule of the folder above applies to it or to what is made
# in it; Initialize-JlsNative must have run), a junction or
# link at it or above it refused, owner Administrators, and an OWNER RIGHTS
# read rule so that whoever owns something in it cannot change its
# permissions.
function New-JlsAdminFolder {
    param([Parameter(Mandatory = $true)][string]$Path)
    Assert-JlsNoReparse -Path $Path
    if (-not (Test-Path -LiteralPath $Path)) {
        if (-not ('JlsGuard.Native' -as [type])) { throw ('New-JlsAdminFolder ' + $Path + ': needs Initialize-JlsNative first') }
        try { [JlsGuard.Native]::CreateAdminDir([System.IO.Path]::GetFullPath($Path)) }
        catch { throw (Get-JlsInnerException $_.Exception) }
    }
    if (-not (Test-Path -LiteralPath $Path -PathType Container)) { throw ($Path + ' is not a folder') }
    if (Test-JlsReparse $Path) { throw ($Path + ' is a junction or link; use a plain folder') }
    Set-JlsAdminOwner -Path $Path
    Add-JlsAce -Path $Path -Sid $JlsOwnerRightsSid -Rights 0x1200A9
}

# The folders of one run made by an elevated jlsmooth-run.ps1:
#   RunnerDir  <Root>\<Run>-runner: the runner's arguments file, end file
#              and outage CSV. Admins only; the probe account may read.
#   RunDir     <Root>\<Run>: the probe's results. A probe with a filtered
#              token gets Modify there (and the runner only reads what is
#              in it); an elevated probe gets nothing (it writes as admin,
#              so the folder must stay admin-only).
# Before it makes anything or changes any permission it checks -Run
# (Get-JlsRunNameProblems), -Root and what is there already. It throws, with
# nothing changed, for a bad name or a junction, link or file in place of a
# run folder, and for an old run folder whose permissions are not those this
# function gives (owner Administrators, SYSTEM or TrustedInstaller, and the
# OWNER RIGHTS read rule): such a folder may have been changed by others, so
# nothing in it is looked at. It returns Problems, with nothing changed, for
# what others may change: -Root (with every folder above, a rule on -Root
# that would give others write access to what is made in it, and a junction
# or link at -Root or above it, up to the drive root; then nothing under
# -Root is looked at), an old run folder with a rule that lets others
# change it (the probe's Modify rule on the run folder of a filtered probe
# aside; then nothing in it is looked at), an old run folder or anything in
# it that others may read, or whose rules would let others read what the
# runner or the probe makes there later (Get-JlsReadInside, the probe
# account aside: an older version gave Users read; what is in old Edge
# profiles aside, $JlsEdgeProfiles), the task folder of an elevated probe,
# a junction or link anywhere inside the runner folder (the runner writes
# there; also when it has the expected rules already), and a junction or
# link inside a run folder whose permissions are about to change (new
# rules spread into what it holds). Those scans run only on folders nobody
# else can change, so what they find cannot change behind them. After the
# change it checks the folders again. The caller stops when there is any
# problem.
function New-JlsRunFolders {
    param([Parameter(Mandatory = $true)][string]$Root, [Parameter(Mandatory = $true)][string]$Run,
        [Parameter(Mandatory = $true)][string]$ProbeSid, [Parameter(Mandatory = $true)][bool]$ProbeElevated)
    $names = @(Get-JlsRunNameProblems -Root $Root -Run $Run)
    if ($names.Count -gt 0) { throw ($names -join '; ') }
    $runDir = Join-Path $Root $Run
    $runnerDir = Join-Path $Root ($Run + '-runner')
    $sidType = [System.Security.Principal.SecurityIdentifier]
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $stop = New-Object System.Collections.Generic.List[string]
    $bad = New-Object System.Collections.Generic.List[string]
    foreach ($l in @(Get-JlsPathProblems -Dirs @($Root))) { $bad.Add($l) }
    if ($bad.Count -gt 0) { return New-Object psobject -Property @{ RunDir = $runDir; RunnerDir = $runnerDir; Problems = $bad.ToArray() } }
    foreach ($d in @($runnerDir, $runDir)) {
        $a = $null
        try { $a = Get-JlsItemAttributes $d } catch { $stop.Add($d + ': ' + $_.Exception.Message); continue }
        if ($null -eq $a) { continue }
        if (([int]$a -band [int][System.IO.FileAttributes]::ReparsePoint) -ne 0) { $stop.Add($d + ' is a junction or link; use a plain folder'); continue }
        if (([int]$a -band [int][System.IO.FileAttributes]::Directory) -eq 0) { $stop.Add($d + ' is not a folder'); continue }
        # Used again only when nobody else could have changed it since this
        # function made it: owner Administrators (or SYSTEM,
        # TrustedInstaller), the OWNER RIGHTS read rule (what the probe made
        # in it cannot get other rules either), and no rule that lets others
        # change it, the probe's own Modify rule on the run folder of a
        # filtered probe aside. Checked before anything in it is looked at:
        # a folder others may change could change while it is scanned.
        $owner = (Get-Acl -LiteralPath $d).GetOwner($sidType).Value
        if ($JlsTrustedSids -notcontains $owner) { $stop.Add($d + ' is owned by ' + $owner + ', not by Administrators: not made by this script, or changed since; use a new -Run'); continue }
        if (-not (Test-JlsHasAce -Path $d -Sid $JlsOwnerRightsSid -Rights 0x1200A9)) { $stop.Add($d + ' has no OWNER RIGHTS read rule: not made by this script; use a new -Run'); continue }
        $grant = [System.IO.Path]::GetFullPath($d) + ': ' + $ProbeSid + ' ' + [string][System.Security.AccessControl.FileSystemRights]0x1301BF
        $keep = ($d -eq $runDir -and -not $ProbeElevated -and (Test-JlsHasAce -Path $d -Sid $ProbeSid -Rights 0x1301BF))
        $acl = @(@(Get-JlsWriteProblems -Path $d -Kind dir) + @(Get-JlsInheritProblems -Path ([System.IO.Path]::GetFullPath($d))) | Where-Object { -not ($keep -and $_ -eq $grant) })
        if ($acl.Count -gt 0) { foreach ($l in $acl) { if (-not $bad.Contains($l)) { $bad.Add($l) } }; continue }
        # Nobody else may read the folder, anything in it, or what the
        # runner or the probe makes there later (rules that spread into
        # new files and folders count), the probe account aside. Scanned
        # only now that nobody else can change the folder; a problem here
        # does not stop the junction scan below.
        foreach ($l in @(Get-JlsReadInside -Path $d -Allow @($ProbeSid) -Shallow @((Join-Path $d $JlsEdgeProfiles)))) { if (-not $bad.Contains($l)) { $bad.Add($l) } }
        # The rules the folder gets below; a new one spreads into what the
        # folder holds, so no junction or link may be in it then. The
        # runner writes into its folder: never a junction or link in it.
        $rules = New-Object System.Collections.Generic.List[object]
        $rules.Add(@($JlsOwnerRightsSid, 0x1200A9))
        if ($d -eq $runnerDir) { $rules.Add(@($ProbeSid, 0x1200A9)) } elseif (-not $ProbeElevated) { $rules.Add(@($ProbeSid, 0x1301BF)) }
        $change = $false
        foreach ($x in $rules) { if (-not (Test-JlsHasAce -Path $d -Sid $x[0] -Rights $x[1])) { $change = $true } }
        if ($change -or $d -eq $runnerDir) { foreach ($l in @(Get-JlsReparseInside -Path $d)) { if (-not $bad.Contains($l)) { $bad.Add($l) } } }
    }
    if ($stop.Count -gt 0) { throw ($stop -join '; ') }
    if ($ProbeElevated -and $bad.Count -eq 0) {
        # A grant left from an earlier run with a filtered token.
        foreach ($l in @(Get-JlsBelowProblems -Base $runDir -Path (Join-Path $runDir 'task') -Kind dir -Owner $me)) { if (-not $bad.Contains($l)) { $bad.Add($l) } }
    }
    if ($bad.Count -gt 0) { return New-Object psobject -Property @{ RunDir = $runDir; RunnerDir = $runnerDir; Problems = $bad.ToArray() } }

    # New folders are made with owner Administrators and protected rules
    # (New-JlsAdminFolder); that helper compiles in -Root, checked above.
    Initialize-JlsNative -TempDir $Root

    New-JlsAdminFolder -Path $runnerDir
    Add-JlsAce -Path $runnerDir -Sid $ProbeSid -Rights 0x1200A9
    New-JlsAdminFolder -Path $runDir
    if (-not $ProbeElevated) { Add-JlsAce -Path $runDir -Sid $ProbeSid -Rights 0x1301BF }
    $dirs = $(if ($ProbeElevated) { @($runnerDir, $runDir) } else { @($runnerDir, $Root) })
    foreach ($l in @(Get-JlsPathProblems -Dirs $dirs)) { $bad.Add($l) }
    if ($ProbeElevated) {
        foreach ($l in @(Get-JlsPathProblems -Dirs @((Join-Path $runDir 'task')) | Where-Object { $_ -notlike '*: missing' })) { if (-not $bad.Contains($l)) { $bad.Add($l) } }
    }
    return New-Object psobject -Property @{ RunDir = $runDir; RunnerDir = $runnerDir; Problems = $bad.ToArray() }
}

# Where an elevated probe writes: only under an admin-only -Root (no
# junction or link at it or above it; else nothing under it is looked at),
# and only
# where no one else may change or swap a folder or file on the way
# (Get-JlsBelowProblems; -Owner as there). -Dirs are the output folders,
# -Files the files it writes or reads there besides the run folder's own
# (log, done file, ...). -RunDir: an old run folder may hold files and
# folders from before; each of its entries is checked the same way, so a
# junction, a link or a file others may change is refused before the probe
# writes. Then nobody else (-Owner aside) may read an old run folder or
# anything in it (what is in old Edge profiles aside, $JlsEdgeProfiles),
# an output folder or file there already, or what an output folder would
# pass on to a new file (Get-JlsReadInside, Get-JlsReadProblems; a log in
# a -Root that lets Users read is refused).
# Returns the problems; nothing is made when there is any. Missing folders
# are made with owner Administrators and protected rules with an OWNER
# RIGHTS read rule from the start (New-JlsAdminFolder); folders there
# already only get owner Administrators (no new rule spreads into what
# they hold).
function Initialize-JlsAdminOutput {
    param([Parameter(Mandatory = $true)][string]$Root, [string[]]$Dirs = @(), [string[]]$Files = @(), [string]$RunDir = '', [string]$Owner = '')
    $bad = New-Object System.Collections.Generic.List[string]
    foreach ($l in @(Get-JlsPathProblems -Dirs @($Root))) { $bad.Add($l) }
    if ($bad.Count -gt 0) { return $bad.ToArray() }
    $checks = New-Object System.Collections.Generic.List[object]
    foreach ($d in $Dirs) { if ($d) { $checks.Add(@($d, 'dir')) } }
    foreach ($f in $Files) { if ($f) { $checks.Add(@($f, 'file')) } }
    if ($RunDir) {
        try {
            $a = Get-JlsItemAttributes $RunDir
            if ($null -ne $a -and ([int]$a -band [int][System.IO.FileAttributes]::ReparsePoint) -eq 0 -and ([int]$a -band [int][System.IO.FileAttributes]::Directory) -ne 0) {
                foreach ($e in (New-Object System.IO.DirectoryInfo($RunDir)).GetFileSystemInfos()) {
                    $checks.Add(@($e.FullName, $(if (([int]$e.Attributes -band [int][System.IO.FileAttributes]::Directory) -ne 0) { 'dir' } else { 'file' })))
                }
            }
        }
        catch { $bad.Add($RunDir + ': cannot list (' + $_.Exception.Message + ')') }
    }
    foreach ($c in $checks) {
        foreach ($l in @(Get-JlsBelowProblems -Base $Root -Path $c[0] -Kind $c[1] -Owner $Owner)) { if (-not $bad.Contains($l)) { $bad.Add($l) } }
    }
    if ($bad.Count -gt 0) { return $bad.ToArray() }
    # Nobody else may read what the probe writes (-Owner, its own account,
    # aside): an old run folder and everything in it (the probe writes into
    # folders and files there), each output folder there already with what
    # it would pass on to a new file, and each file there already. Checked
    # only now that nobody else can change them.
    $allow = @($Owner)
    if ($RunDir -and (Test-Path -LiteralPath $RunDir -PathType Container)) {
        foreach ($l in @(Get-JlsReadInside -Path $RunDir -Allow $allow -Shallow @((Join-Path $RunDir $JlsEdgeProfiles)))) { if (-not $bad.Contains($l)) { $bad.Add($l) } }
    }
    foreach ($c in $checks) {
        if (-not (Test-Path -LiteralPath $c[0])) { continue }
        foreach ($l in @(Get-JlsReadProblems -Path ([System.IO.Path]::GetFullPath($c[0])) -Allow $allow)) { if (-not $bad.Contains($l)) { $bad.Add($l) } }
    }
    if ($bad.Count -gt 0) { return $bad.ToArray() }
    # New folders: owner Administrators from the start (New-JlsAdminFolder);
    # the helper compiles in -Root, checked above.
    Initialize-JlsNative -TempDir $Root
    $rootFull = [System.IO.Path]::GetFullPath($Root).TrimEnd('\')
    foreach ($d in $Dirs) {
        if (-not $d) { continue }
        $full = [System.IO.Path]::GetFullPath($d).TrimEnd('\')
        if ([string]::Equals($full, $rootFull, [System.StringComparison]::OrdinalIgnoreCase)) { continue }
        $p = $rootFull
        foreach ($part in $full.Substring($rootFull.Length + 1).Split('\')) {
            $p = $p + '\' + $part
            if (-not (Test-Path -LiteralPath $p)) { New-JlsAdminFolder -Path $p }
        }
        Set-JlsAdminOwner -Path $full
    }
    return @()
}

# Throws when Get-JlsBelowProblems finds anything for one of -Paths (a
# junction or link on the way, or a file or folder others may change).
function Assert-JlsBelow {
    param([Parameter(Mandatory = $true)][string]$Base, [Parameter(Mandatory = $true)][string[]]$Paths, [string]$Owner = '')
    $bad = New-Object System.Collections.Generic.List[string]
    foreach ($p in $Paths) {
        foreach ($l in @(Get-JlsBelowProblems -Base $Base -Path $p -Kind file -Owner $Owner)) { if (-not $bad.Contains($l)) { $bad.Add($l) } }
    }
    if ($bad.Count -gt 0) { throw ('others can change or swap ' + ($Paths -join ', ') + ': ' + ($bad -join '; ')) }
}

# Writes a whole file at once (a reader sees the old or the new content,
# never a part): into a new tmp file of its own (a new name each time, made
# only where nothing is there, so never through a link or hard link left in
# its place), then put in place of the file (a hard link in place of the
# file loses that name; what it links to is not written). With -Base (the
# elevated runner: its admin-only -Root) the file and the tmp file are
# checked before the tmp file is made and again before it is put in place
# (Get-JlsBelowProblems; -Owner as there): a junction or link on the way
# or a file others may change stops the write. A tmp file left by a failed
# write is deleted.
function Write-JlsFile {
    param([Parameter(Mandatory = $true)][string]$Path, [string]$Text = '', [string]$Base = '', [string]$Owner = '')
    $tmp = $Path + '.' + [guid]::NewGuid().ToString('N') + '.tmp'
    if ($Base) { Assert-JlsBelow -Base $Base -Paths @($Path, $tmp) -Owner $Owner }
    $bytes = (New-Object System.Text.UTF8Encoding($false)).GetBytes($Text)
    $left = $false
    try {
        $fs = New-Object System.IO.FileStream($tmp, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
        $left = $true
        try { $fs.Write($bytes, 0, $bytes.Length) } finally { $fs.Dispose() }
        # A reader may hold the file open for a moment: retry (up to 1 s).
        for ($i = 1; ; $i++) {
            if ($Base) { Assert-JlsBelow -Base $Base -Paths @($Path, $tmp) -Owner $Owner }
            try {
                if ([System.IO.File]::Exists($Path)) { [System.IO.File]::Replace($tmp, $Path, [System.Management.Automation.Language.NullString]::Value) }
                else { [System.IO.File]::Move($tmp, $Path) }
                $left = $false
                return
            }
            catch { if ($i -ge 20) { throw }; Start-Sleep -Milliseconds 50 }
        }
    }
    finally { if ($left) { try { [System.IO.File]::Delete($tmp) } catch { } } }
}
