<#
.SYNOPSIS
  Turns one run folder of probe files into summary.md, summary.csv and
  quality-scores.csv (Windows PowerShell 5.1; runs on any Windows machine).

.DESCRIPTION
  Reads every <set>-latency.csv, <set>-fps-<content>.csv, <A|B>-outage.csv
  (+ -outage-frames.csv) and <set>-quality-<content>.csv in the run folder with
  their .meta.txt files, and writes the results to <run>\analysis\ (or -Out).

  -RttJerislink / -RttParsec: the median network round trip in ms for each
  app (tailscale ping for the direct path, the Parsec overlay for Parsec).
  They are only used for the g2g estimate; without them that column is
  empty.

  Exit code: 0 all sets valid, 1 some set is not valid (listed at the end of
  summary.md), 2 error.
#>
param(
    [string]$Run = '',
    [string]$Root = '',
    [string]$Dir = '',
    [double]$RttJerislink = [double]::NaN,
    [double]$RttParsec = [double]::NaN,
    [string]$Out = ''
)

$ErrorActionPreference = 'Stop'
try {
    if (-not $Dir) {
        if (-not $Run) { throw 'give -Run <run folder name> (under -Root) or -Dir <path>' }
        if (-not $Root) { $Root = Split-Path -Parent $PSScriptRoot }
        $Dir = Join-Path $Root $Run
    }
    if (-not (Test-Path -LiteralPath $Dir)) { throw ('no folder ' + $Dir) }
    $Dir = (Resolve-Path -LiteralPath $Dir).Path
    if (-not $Out) { $Out = Join-Path $Dir 'analysis' }
    if (-not ('JlSmooth.Page' -as [type])) {
        Add-Type -AssemblyName System.Drawing
        Add-Type -Path (Join-Path $PSScriptRoot 'JlSmooth.cs') -ReferencedAssemblies System.Drawing
    }
    $invalid = $null
    $md = [JlSmooth.Analyzer]::Run($Dir, $Out, $RttJerislink, $RttParsec, [ref]$invalid)
    Write-Output $md
    Write-Output ('written to ' + $Out)
    if ($invalid.Count -gt 0) { exit 1 }
    exit 0
}
catch {
    Write-Output ('ERROR: ' + $_.Exception.Message)
    exit 2
}
