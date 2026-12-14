# Builds the published JerisLink host setup (review of #107, round 5, item 3):
#   1. the uninstall helper JerisLinkHostUninstall.exe (bootstrap\, CMake and
#      Visual Studio);
#   2. the Inno Setup setup (JerisLinkHost.iss, Inno Setup 6.7.1), which
#      installs the helper next to its uninstaller (uninsNNN.exe);
#   3. the bootstrapper JerisLinkHostSetup.exe (bootstrap\), which carries that
#      setup and its SHA-256, copied to <OutDir>\<BaseName>.exe.
# Needs ..\build\Release\JerisLinkHost.exe (built first), CMake, Visual Studio
# 2022 (C++ and the Windows SDK) and Inno Setup 6.
#
#   pwsh -NoProfile -File installer\build-setup.ps1 [-Version x.y.z] [-OutDir <dir>]
#     [-BaseName <name>] [-PayloadSha256 <64 hex>] [-IsccArgs '/DName=value', ...]
#
# -Version     the version (default: the VERSION file at the repository root,
#              and ISCC reads it there itself)
# -OutDir      where the setup goes (default: installer\dist)
# -BaseName    its name without .exe (default: JerisLinkHost-<version>-windows-x64-setup)
# -PayloadSha256  the SHA-256 the bootstrapper checks the Inno Setup setup
#              against instead of its own (CI builds one that refuses it)
# -IsccArgs    more ISCC arguments (CI: /DHostSetupSha256=...); not /O or /F
param(
    [string]$Version = '',
    [string]$OutDir = '',
    [string]$BaseName = '',
    [string]$PayloadSha256 = '',
    [string[]]$IsccArgs = @()
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3

$installer = $PSScriptRoot
$hostDir = Split-Path -Parent $installer
$bootstrap = Join-Path $installer 'bootstrap'
$iss = Join-Path $installer 'JerisLinkHost.iss'
$versionGiven = $PSBoundParameters.ContainsKey('Version') -and $Version
if (-not $versionGiven) { $Version = (Get-Content -LiteralPath (Join-Path $hostDir '..\..\VERSION') -TotalCount 1).Trim() }
if ($Version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+$') { throw "the version must be MAJOR.MINOR.PATCH, got '$Version'" }
if (-not $OutDir) { $OutDir = Join-Path $installer 'dist' }
if (-not $BaseName) { $BaseName = "JerisLinkHost-$Version-windows-x64-setup" }
# Review of #107 (round 6, item 5): the work folder build\setup\<BaseName> is
# deleted and made again, so '.' and '..' (and names Windows trims to them,
# ending in '.') are refused.
if ($BaseName -eq '.' -or $BaseName -eq '..') { throw "-BaseName '$BaseName': not '.' or '..'" }
if ($BaseName -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]*$') { throw "-BaseName '$BaseName': a letter or digit first, then letters, digits, '.', '_' and '-' only" }
if ($BaseName.EndsWith('.')) { throw "-BaseName '$BaseName': must not end in '.'" }
if ($PayloadSha256 -and $PayloadSha256 -cnotmatch '^[0-9a-f]{64}$') { throw "-PayloadSha256 must be 64 lowercase hex digits, got '$PayloadSha256'" }
foreach ($a in $IsccArgs) { if ($a -match '^[/-][OoFf]') { throw "-IsccArgs '$a': the output folder and name are this script's" } }
$hostExe = Join-Path $hostDir 'build\Release\JerisLinkHost.exe'
if (-not (Test-Path -LiteralPath $hostExe -PathType Leaf)) { throw "no $hostExe (build the JerisLinkHost target first)" }

$iscc = Join-Path ${env:ProgramFiles(x86)} 'Inno Setup 6\ISCC.exe'
if (-not (Test-Path -LiteralPath $iscc)) { $iscc = (Get-Command ISCC.exe -ErrorAction Stop).Source }
$cmake = (Get-Command cmake -ErrorAction Stop).Source

function Invoke-Tool([string]$What, [string]$Exe, [string[]]$Arguments) {
    Write-Host "build-setup: $What"
    & $Exe @Arguments | ForEach-Object { Write-Host "  $_" }
    if ($LASTEXITCODE -ne 0) { throw "build-setup: $What failed (exit $LASTEXITCODE)" }
}

# Fresh folders every time: nothing cached from another version or payload.
# Round 6, item 5: only a folder right inside build\setup is ever deleted.
# Review of #107 (round 7, item 3): and only through real folders. build,
# build\setup and the work folder are each refused when they are a link
# (junction or symbolic link): the path would compare equal but lead outside
# the repository. Inside the work folder, a link is deleted itself, never
# followed (Remove-Tree).
$buildRoot = [IO.Path]::GetFullPath((Join-Path $hostDir 'build'))
$setupRoot = [IO.Path]::GetFullPath((Join-Path $buildRoot 'setup'))
$work = [IO.Path]::GetFullPath((Join-Path $setupRoot $BaseName))
if (-not [string]::Equals([IO.Path]::GetDirectoryName($work), $setupRoot, [StringComparison]::OrdinalIgnoreCase)) {
    throw "-BaseName '$BaseName': the work folder $work is not right inside $setupRoot"
}
foreach ($p in $buildRoot, $setupRoot, $work) {
    $item = Get-Item -LiteralPath $p -Force -ErrorAction SilentlyContinue
    if ($item -and ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "$p is a link (junction or symbolic link), not a folder: nothing deleted or made"
    }
    if ($item -and -not $item.PSIsContainer) { throw "$p is a file, not a folder: nothing deleted or made" }
}
function Remove-Tree([string]$Dir) {
    foreach ($e in @((New-Object IO.DirectoryInfo $Dir).GetFileSystemInfos())) {
        if ($e.Attributes -band [IO.FileAttributes]::ReparsePoint) { $e.Delete(); continue }
        if ($e.Attributes -band [IO.FileAttributes]::ReadOnly) { $e.Attributes = $e.Attributes -band -bnot [IO.FileAttributes]::ReadOnly }
        if ($e.Attributes -band [IO.FileAttributes]::Directory) { Remove-Tree $e.FullName }
        $e.Delete()
    }
}
if (Test-Path -LiteralPath $work) { Remove-Tree $work; [IO.Directory]::Delete($work) }
$helperBuild = Join-Path $work 'helper'
$innoOut = Join-Path $work 'inno'
$setupBuild = Join-Path $work 'setup'
New-Item -ItemType Directory -Force -Path $helperBuild, $innoOut, $setupBuild | Out-Null

# 1. The uninstall helper.
Invoke-Tool 'configure the uninstall helper' $cmake @('-S', $bootstrap, '-B', $helperBuild, '-A', 'x64', "-DJL_VERSION_OVERRIDE=$Version")
Invoke-Tool 'build the uninstall helper' $cmake @('--build', $helperBuild, '--config', 'Release', '--target', 'JerisLinkHostUninstall')
$helper = Join-Path $helperBuild 'Release\JerisLinkHostUninstall.exe'
if (-not (Test-Path -LiteralPath $helper -PathType Leaf)) { throw "no $helper" }

# 2. The Inno Setup setup, with the helper in it.
$isccArgv = @("/DUninstallHelperExe=$helper")
if ($versionGiven) { $isccArgv += "/DMyAppVersion=$Version" }
$isccArgv += $IsccArgs
$isccArgv += @("/O$innoOut", "/F$BaseName-inno", $iss)
Invoke-Tool 'compile the Inno Setup setup' $iscc $isccArgv
$inno = Join-Path $innoOut "$BaseName-inno.exe"
if (-not (Test-Path -LiteralPath $inno -PathType Leaf)) { throw "no $inno" }

# 3. The bootstrapper, with the Inno Setup setup and its SHA-256 in it.
Invoke-Tool 'configure the bootstrapper' $cmake @('-S', $bootstrap, '-B', $setupBuild, '-A', 'x64', "-DJL_VERSION_OVERRIDE=$Version",
    "-DJL_PAYLOAD=$inno", "-DJL_PAYLOAD_SHA256=$PayloadSha256")
Invoke-Tool 'build the bootstrapper' $cmake @('--build', $setupBuild, '--config', 'Release', '--target', 'JerisLinkHostSetup')
$boot = Join-Path $setupBuild 'Release\JerisLinkHostSetup.exe'
if (-not (Test-Path -LiteralPath $boot -PathType Leaf)) { throw "no $boot" }

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$out = Join-Path $OutDir "$BaseName.exe"
Copy-Item -LiteralPath $boot -Destination $out -Force
foreach ($f in $helper, $inno, $out) { Write-Host ("build-setup: {0}  {1}" -f (Get-FileHash -LiteralPath $f -Algorithm SHA256).Hash.ToLowerInvariant(), $f) }
Write-Host "build-setup: $out"
