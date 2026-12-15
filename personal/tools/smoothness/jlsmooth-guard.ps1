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
                            folder above it that let others change it
    Get-JlsPathProblems     the same for many files and folders, no repeats;
                            a missing path is a problem
    Test-JlsFullToken       whether Windows runs an account elevated even at
                            run level Limited (UAC off, or the built-in
                            Administrator without FilterAdministratorToken)
    New-JlsRunFolders       <Root>\<Run>-runner (the runner's own files; the
                            probe may only read) and <Root>\<Run> (the
                            probe's results: Modify for a probe with a
                            filtered token, admins only for an elevated one)
    Initialize-JlsAdminOutput  the output folders of an elevated probe, only
                            under an admin-only root
    Set-JlsAdminOwner       owner Administrators instead of the current user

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

# Adds an allow rule (this folder, subfolders and files) unless the same
# explicit rule is there already.
function Add-JlsAce {
    param([Parameter(Mandatory = $true)][string]$Path, [Parameter(Mandatory = $true)][string]$Sid, [Parameter(Mandatory = $true)][int]$Rights)
    $sidType = [System.Security.Principal.SecurityIdentifier]
    $inh = [System.Security.AccessControl.InheritanceFlags]'ContainerInherit, ObjectInherit'
    $dir = Get-Item -LiteralPath $Path -Force
    $acl = $dir.GetAccessControl([System.Security.AccessControl.AccessControlSections]::Access)
    foreach ($r in $acl.GetAccessRules($true, $false, $sidType)) {
        if ($r.IdentityReference.Value -eq $Sid -and $r.AccessControlType -eq 'Allow' -and [int]$r.FileSystemRights -eq $Rights -and $r.InheritanceFlags -eq $inh -and [int]$r.PropagationFlags -eq 0) { return }
    }
    $rule = New-Object System.Security.AccessControl.FileSystemAccessRule((New-Object System.Security.Principal.SecurityIdentifier($Sid)), ([System.Security.AccessControl.FileSystemRights]$Rights), $inh, 'None', 'Allow')
    $acl.AddAccessRule($rule)
    $dir.SetAccessControl($acl)
}

# A folder under an admin-only parent: made if missing, a junction or link
# refused, owner Administrators, and an OWNER RIGHTS read rule so that
# whoever owns something in it cannot change its permissions.
function New-JlsAdminFolder {
    param([Parameter(Mandatory = $true)][string]$Path)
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
# Problems lists what others may change in either folder (with every folder
# above); the caller stops when there is any.
function New-JlsRunFolders {
    param([Parameter(Mandatory = $true)][string]$Root, [Parameter(Mandatory = $true)][string]$Run,
        [Parameter(Mandatory = $true)][string]$ProbeSid, [Parameter(Mandatory = $true)][bool]$ProbeElevated)
    $runDir = Join-Path $Root $Run
    $runnerDir = Join-Path $Root ($Run + '-runner')
    New-JlsAdminFolder -Path $runnerDir
    Add-JlsAce -Path $runnerDir -Sid $ProbeSid -Rights 0x1200A9
    New-JlsAdminFolder -Path $runDir
    if (-not $ProbeElevated) { Add-JlsAce -Path $runDir -Sid $ProbeSid -Rights 0x1301BF }
    $bad = New-Object System.Collections.Generic.List[string]
    $dirs = $(if ($ProbeElevated) { @($runnerDir, $runDir) } else { @($runnerDir, $Root) })
    foreach ($l in @(Get-JlsPathProblems -Dirs $dirs)) { $bad.Add($l) }
    if ($ProbeElevated) {
        # A grant left from an earlier run with a filtered token.
        foreach ($l in @(Get-JlsPathProblems -Dirs @((Join-Path $runDir 'task')) | Where-Object { $_ -notlike '*: missing' })) { if (-not $bad.Contains($l)) { $bad.Add($l) } }
    }
    return New-Object psobject -Property @{ RunDir = $runDir; RunnerDir = $runnerDir; Problems = $bad.ToArray() }
}

# The output folders of an elevated probe: only under an admin-only Root,
# and only where no one else may change them; made (owner Administrators)
# when that holds. Returns the problems; nothing is made when there is any.
function Initialize-JlsAdminOutput {
    param([Parameter(Mandatory = $true)][string]$Root, [string[]]$Dirs = @())
    $bad = New-Object System.Collections.Generic.List[string]
    foreach ($l in @(Get-JlsPathProblems -Dirs @($Root))) { $bad.Add($l) }
    $rootFull = [System.IO.Path]::GetFullPath($Root).TrimEnd('\') + '\'
    foreach ($d in $Dirs) {
        if (-not $d) { continue }
        $full = [System.IO.Path]::GetFullPath($d).TrimEnd('\')
        if (-not ($full + '\').StartsWith($rootFull, [System.StringComparison]::OrdinalIgnoreCase)) { $bad.Add($d + ': not under ' + $Root); continue }
        # The nearest folder that exists, and everything above it.
        $p = $full
        while (-not (Test-Path -LiteralPath $p)) { $p = [System.IO.Path]::GetDirectoryName($p) }
        foreach ($l in @(Get-JlsPathProblems -Dirs @($p))) { if (-not $bad.Contains($l)) { $bad.Add($l) } }
        if ((Test-Path -LiteralPath $full) -and (Test-JlsReparse $full)) { $bad.Add($full + ': junction or link') }
    }
    if ($bad.Count -gt 0) { return $bad.ToArray() }
    foreach ($d in $Dirs) {
        if (-not $d) { continue }
        if (-not (Test-Path -LiteralPath $d)) { New-Item -ItemType Directory -Force -Path $d | Out-Null }
        Set-JlsAdminOwner -Path $d
    }
    return @()
}
