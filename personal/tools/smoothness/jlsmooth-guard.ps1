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
    Write-JlsFile           a whole file at once, through a new tmp file of
                            its own; with -Base, the file and its tmp file
                            are checked (Get-JlsBelowProblems) before each
                            step
    Get-JlsDataFileProblem  whether a file the runner reads as data is a
                            plain file with no junction or link at it or
                            above it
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
  follows them, so the change would land somewhere nobody checked.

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

# Get-JlsWriteProblems for files and folders, one line per problem, no
# repeats; a path that does not exist is a problem too.
function Get-JlsPathProblems {
    param([string[]]$Files = @(), [string[]]$Dirs = @())
    $all = New-Object System.Collections.Generic.List[string]
    foreach ($pair in @(@($Files, 'file', 'Leaf'), @($Dirs, 'dir', 'Container'))) {
        foreach ($f in @($pair[0])) {
            if (-not $f) { continue }
            if (-not (Test-Path -LiteralPath $f -PathType $pair[2])) { $l = $f + ': missing'; if (-not $all.Contains($l)) { $all.Add($l) }; continue }
            foreach ($l in @(Get-JlsWriteProblems -Path $f -Kind $pair[1])) { if (-not $all.Contains($l)) { $all.Add($l) } }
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

# '' when a file the runner reads as data (from the probe's run folder) is a
# plain file with no junction or link at it or in any folder above it;
# otherwise why not.
function Get-JlsDataFileProblem {
    param([Parameter(Mandatory = $true)][string]$Path)
    $l = @(Get-JlsReparseOnPath -Path $Path)
    if ($l.Count -gt 0) { return ($l -join '; ') }
    $a = $null
    try { $a = Get-JlsItemAttributes $Path } catch { return ($Path + ': ' + $_.Exception.Message) }
    if ($null -eq $a) { return ($Path + ': missing') }
    if (([int]$a -band [int][System.IO.FileAttributes]::Directory) -ne 0) { return ($Path + ': a folder, not a file') }
    return ''
}

# Each file or folder from below -Base down to -Path (a file, or with
# -Kind dir a folder), as far as they exist: a junction or link on the way
# (which could send the path anywhere), or an owner or access rule that lets
# someone outside $JlsTrustedSids change one (Get-JlsAclProblems; -Owner as
# there). A junction or link at -Base or above it is a problem too; the
# owners and rules of -Base and the folders above it are not checked here
# (see Get-JlsPathProblems). A path outside -Base is a problem. Nothing is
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

# Whether -Run names one plain folder right under -Root, as is, that is not
# a runner folder: 1 to 64 letters, digits, dots, dashes and underscores,
# starting with a letter or digit, not ending in a dot or in -runner (any
# case), not a device name (CON, NUL, COM1 ... also with an extension). So
# it cannot leave -Root, be changed by Windows (a trailing dot or space, an
# 8.3 short name with ~) or meet the runner folder of another run. One line
# per problem; none when it is fine.
function Get-JlsRunNameProblems {
    param([Parameter(Mandatory = $true)][string]$Root, [string]$Run)
    $what = '-Run [' + $Run + ']'
    if ($Run -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,63}\z') { return ($what + ': use 1 to 64 letters, digits, dots, dashes or underscores, starting with a letter or digit') }
    $bad = New-Object System.Collections.Generic.List[string]
    if ($Run.EndsWith('.')) { $bad.Add($what + ': ends in a dot, which Windows drops') }
    if ($Run -match '-runner\z') { $bad.Add($what + ': ends in -runner, the name of a runner folder') }
    if ($Run.Split('.')[0] -match '^(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])\z') { $bad.Add($what + ': a device name') }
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

# A folder under an admin-only parent: made if missing, a junction or link
# at it or above it refused, owner Administrators, and an OWNER RIGHTS read
# rule so that whoever owns something in it cannot change its permissions.
function New-JlsAdminFolder {
    param([Parameter(Mandatory = $true)][string]$Path)
    Assert-JlsNoReparse -Path $Path
    if (-not (Test-Path -LiteralPath $Path)) { New-Item -ItemType Directory -Path $Path | Out-Null }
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
# nothing changed, for a bad name or a junction, link, file or folder of
# another owner in place of a run folder. It returns Problems, with nothing
# changed, for what others may change: -Root (with every folder above, and
# a junction or link at -Root or above it, up to the drive root; then
# nothing under -Root is looked at), the runner folder, the run folder of an
# elevated probe and its task folder, a junction or link anywhere inside the
# runner folder (the runner writes there; also when it has the expected
# rules already), and a junction or link inside a run folder whose
# permissions are about to change (new rules spread into what it holds).
# After the change it checks the folders again. The caller stops when there
# is any problem.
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
        $owner = (Get-Acl -LiteralPath $d).GetOwner($sidType).Value
        if ($JlsTrustedSids -notcontains $owner -and $owner -ne $me) { $stop.Add($d + ' is owned by ' + $owner); continue }
        # Admins only (the runner folder; the run folder of an elevated
        # probe). The owner may still be this user: it becomes
        # Administrators below.
        if ($d -eq $runnerDir -or $ProbeElevated) {
            $mine = [System.IO.Path]::GetFullPath($d) + ': owner ' + $me
            foreach ($l in @(Get-JlsWriteProblems -Path $d -Kind dir)) { if ($l -ne $mine -and -not $bad.Contains($l)) { $bad.Add($l) } }
        }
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
    if ($ProbeElevated -and $stop.Count -eq 0) {
        # A grant left from an earlier run with a filtered token.
        foreach ($l in @(Get-JlsBelowProblems -Base $runDir -Path (Join-Path $runDir 'task') -Kind dir -Owner $me)) { if (-not $bad.Contains($l)) { $bad.Add($l) } }
    }
    if ($stop.Count -gt 0) { throw ($stop -join '; ') }
    if ($bad.Count -gt 0) { return New-Object psobject -Property @{ RunDir = $runDir; RunnerDir = $runnerDir; Problems = $bad.ToArray() } }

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
# writes. Returns the problems; nothing is made when there is any. Missing
# folders are made with owner Administrators and an OWNER RIGHTS read rule
# (New-JlsAdminFolder); folders there already only get owner Administrators
# (no new rule spreads into what they hold).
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
