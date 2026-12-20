#requires -Version 7.0
<#
.SYNOPSIS
    Build WinShell and run its lightweight quality checks.

.DESCRIPTION
    Checks the built-in manual coverage, daemon protocol/session self-tests,
    and targeted regressions for corrected parser/applet edge cases. Use -Proof
    to include the Lean model build.

.PARAMETER NoBuild
    Reuse source\build\winshell.exe and winshelld.exe from an earlier build.

.PARAMETER Proof
    Run lake build in source\proof. The matching Lean toolchain must be installed.
#>
[CmdletBinding()]
param(
    [switch]$NoBuild,
    [switch]$Proof
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath (Split-Path -Parent $PSScriptRoot)

function Invoke-Check {
    param(
        [Parameter(Mandatory)][string]$Name,
        [Parameter(Mandatory)][string]$FilePath,
        [string[]]$Arguments = @()
    )

    Write-Host "[verify] $Name" -ForegroundColor Cyan
    & $FilePath @Arguments
    $code = $LASTEXITCODE
    if ($code -ne 0) {
        throw "${Name}: exit code $code"
    }
}

function Invoke-ExpectFailure {
    param(
        [Parameter(Mandatory)][string]$Name,
        [Parameter(Mandatory)][string]$FilePath,
        [Parameter(Mandatory)][string[]]$Arguments
    )
    Write-Host "[verify] $Name" -ForegroundColor Cyan
    & $FilePath @Arguments
    $code = $LASTEXITCODE
    if ($code -eq 0) {
        throw "${Name}: command unexpectedly succeeded"
    }
}

if (-not $NoBuild) {
    Write-Host '[verify] build shell and daemon' -ForegroundColor Cyan
    & (Join-Path $PSScriptRoot '..\build.ps1')
    if (-not $?) { throw 'build.ps1 failed' }
}

$shell = Join-Path (Get-Location) 'build\winshell.exe'
$daemon = Join-Path (Get-Location) 'build\winshelld.exe'
foreach ($binary in @($shell, $daemon)) {
    if (-not (Test-Path -LiteralPath $binary -PathType Leaf)) {
        throw "Required build output is missing: $binary (omit -NoBuild to build it)"
    }
}

Invoke-Check -Name 'manual coverage (man --verify)' -FilePath $shell -Arguments @('-c', 'man --verify')
Invoke-Check -Name 'daemon self-tests' -FilePath $daemon -Arguments @('--selftest')
Invoke-ExpectFailure -Name 'sleep rejects malformed suffix' -FilePath $shell -Arguments @('-c', 'sleep 1sfoo')
Invoke-ExpectFailure -Name 'dd rejects overflowing block size' -FilePath $shell -Arguments @('-c', 'dd bs=18446744073709551615K count=1 if=/dev/null')
Invoke-ExpectFailure -Name 'ANSI-C quote rejects trailing escape' -FilePath $shell -Arguments @('-c', "printf %s `$'trailing\")
Invoke-ExpectFailure -Name 'redirection rejects overflowing descriptor' -FilePath $shell -Arguments @('-c', 'echo unsafe 999999999999999999999999>/dev/null')
$braceOutput = & $shell -c "printf '%s\n' {1..5..2}"
$braceCode = $LASTEXITCODE
if ($braceCode -ne 0 -or (@($braceOutput) -join '|') -ne '1|3|5') {
    throw "brace range smoke check failed (exit=$braceCode; output=$(@($braceOutput) -join '|'))"
}
$hugeVersionOutput = & $shell -c "printf '%s\n' v184467440737095516160 v2 | sort -V"
$hugeVersionCode = $LASTEXITCODE
if ($hugeVersionCode -ne 0 -or (@($hugeVersionOutput) -join '|') -ne 'v2|v184467440737095516160') {
    throw "sort -V large numeric comparison failed (exit=$hugeVersionCode; output=$(@($hugeVersionOutput) -join '|'))"
}
$versionOutput = & $shell -c "printf '%s\n' 1.10 1.2 | sort -V"
$versionCode = $LASTEXITCODE
if ($versionCode -ne 0 -or (@($versionOutput) -join '|') -ne '1.2|1.10') {
    throw "sort -V smoke check failed (exit=$versionCode; output=$(@($versionOutput) -join '|'))"
}
Write-Host '[verify] sort -V numeric comparison' -ForegroundColor Cyan

if ($Proof) {
    $lake = Get-Command lake -ErrorAction SilentlyContinue
    if (-not $lake) { throw 'Proof check requested, but lake was not found in PATH' }
    Push-Location (Join-Path (Get-Location) 'proof')
    try {
        Invoke-Check -Name 'Lean proof build' -FilePath $lake.Source -Arguments @('build')
    } finally {
        Pop-Location
    }
}

Write-Host '[verify] all requested checks passed' -ForegroundColor Green
