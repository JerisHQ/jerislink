# pwsh -NoProfile -File .github/scripts/check-no-dynamic-crt.ps1 <exe-or-dll> [...]
# Fails when a Windows binary imports the dynamic MSVC runtime (MSVCP140.dll,
# VCRUNTIME140*.dll, ucrtbase.dll, api-ms-win-crt-*), which a PC without the
# Visual C++ Redistributable does not have (#95). The builds link /MT
# (JERISLINK_STATIC_CRT, on by default), so the import list must stay free
# of them.

param([Parameter(Mandatory = $true, ValueFromRemainingArguments = $true)][string[]]$Paths)

$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$dumpbin = & $vswhere -latest -products * -find 'VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe' | Select-Object -First 1
if (-not $dumpbin) { throw 'dumpbin.exe not found' }

$crt = '(?i)^\s*((vcruntime|msvcp|concrt|vccorlib)\d+(_[a-z0-9]+)?|ucrtbase)\.dll\s*$|^\s*api-ms-win-crt-'
$bad = 0
foreach ($p in $Paths) {
    if (-not (Test-Path -LiteralPath $p)) { throw "$p not found" }
    $out = & $dumpbin /nologo /dependents $p
    if ($LASTEXITCODE -ne 0) { throw "dumpbin failed on $p ($LASTEXITCODE)" }
    $out | Write-Host
    if (-not ($out -match 'has the following dependencies')) { throw "no import list for $p" }
    $hits = @($out | Where-Object { $_ -match $crt } | ForEach-Object { $_.Trim() })
    if ($hits.Count -gt 0) {
        Write-Host "::error::$p imports the dynamic VC++ runtime: $($hits -join ', ')"
        $bad++
    } else {
        Write-Host "OK: $p does not need the VC++ runtime DLLs"
    }
}
if ($bad -gt 0) { exit 1 }
