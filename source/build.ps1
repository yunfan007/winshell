#requires -Version 7.0
<#
  WinShell Windows build script. GCC/MinGW-w64 is the only C backend.
  GCC 16+ is used for C23 mode and the WinLibs offline bundle.

  Usage:
    pwsh -File .\build.ps1                 # optimized GCC release -> build\
    pwsh -File .\build.ps1 -Config debug  # debug symbols
    pwsh -File .\build.ps1 -Config analyze # GCC -fanalyzer static analysis build
#>
[CmdletBinding()]
param(
    [ValidateSet('release', 'debug', 'analyze')]
    [string]$Config = 'release',
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot

$portableGccBin = Join-Path $env:LOCALAPPDATA 'WinShell\toolchains\gcc\mingw64\bin'
$gccCandidates = @()
$pathGcc = Get-Command x86_64-w64-mingw32-gcc.exe,gcc.exe,gcc -ErrorAction SilentlyContinue | Select-Object -First 1
if ($pathGcc) { $gccCandidates += $pathGcc.Source }
foreach ($name in @('x86_64-w64-mingw32-gcc.exe','gcc.exe')) {
    $portable = Join-Path $portableGccBin $name
    if (Test-Path -LiteralPath $portable) { $gccCandidates += $portable }
}
$gccCommand = $gccCandidates | Where-Object {
    $targetText = (& $_ -dumpmachine 2>$null | Out-String).Trim()
    $LASTEXITCODE -eq 0 -and $targetText -match '^x86_64-w64-mingw32'
} | Select-Object -First 1
if (-not $gccCommand) {
    throw 'GCC 16+ for x86_64-w64-mingw32 is required. Install the project toolchains package, then open a new PowerShell 7 session.'
}
$gccBinDir = Split-Path -Parent $gccCommand
$windresPath = $null
foreach ($name in @('x86_64-w64-mingw32-windres.exe','windres.exe')) {
    $candidate = Join-Path $gccBinDir $name
    if (Test-Path -LiteralPath $candidate) { $windresPath = $candidate; break }
}
if (-not $windresPath) {
    $windresCommand = Get-Command x86_64-w64-mingw32-windres.exe,windres.exe,windres -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($windresCommand) { $windresPath = $windresCommand.Source }
}
if (-not $windresPath) { throw "windres was not found next to $gccCommand or in PATH." }
$windresCommand = [pscustomobject]@{ Source = $windresPath }
$versionText = & $gccCommand --version 2>$null | Select-Object -First 1
if ($LASTEXITCODE -ne 0 -or $versionText -notmatch '([0-9]+)\.[0-9]+') { throw "Unable to read GCC version: $versionText" }
if ([int]$Matches[1] -lt 16) { throw "GCC 16 or newer is required for the project C23 baseline; found $versionText" }

$outDir = if ($Config -eq 'release') { 'build' } else { Join-Path 'build' "$Config-x64" }
$objDir = Join-Path $outDir 'obj'
$daemonObj = Join-Path $objDir 'daemon'
if ($Clean -and (Test-Path -LiteralPath $outDir)) { Remove-Item -LiteralPath $outDir -Recurse -Force }
New-Item -ItemType Directory -Force -Path $objDir,$daemonObj | Out-Null

$allSources = @(Get-ChildItem -LiteralPath 'src' -Recurse -Filter '*.c' | Sort-Object FullName | Select-Object -ExpandProperty FullName)
if (-not $allSources.Count) { throw 'No C sources found under src\.' }
$appSources = @($allSources | Where-Object { $_ -notmatch '[\\/]src[\\/]daemon[\\/]' })
$daemonSources = @($allSources | Where-Object { $_ -match '[\\/]src[\\/](daemon|wire)[\\/]' })

$common = @(
    '-std=c23', '-Wall', '-Wextra', '-Wpedantic', '-Wformat=2', '-Wshadow',
    '-Wconversion', '-Wno-unused-parameter', '-fno-common', '-fno-strict-aliasing', '-mtune=generic',
    '-DMINGW_HAS_SECURE_API=1', '-DWIN32_LEAN_AND_MEAN', '-DUNICODE', '-D_UNICODE',
    '-D_WIN32_WINNT=0x0A00', '-Iinclude'
)
switch ($Config) {
    'release' {
        $compileFlags = $common + @('-O3', '-flto', '-ffunction-sections', '-fdata-sections', '-fstack-protector-strong', '-fstack-clash-protection', '-foptimize-sibling-calls', '-fipa-icf')
        $linkFlags = @('-static', '-static-libgcc', '-flto', '-fuse-linker-plugin', '-Wl,--gc-sections', '-Wl,--dynamicbase', '-Wl,--high-entropy-va', '-Wl,--nxcompat')
    }
    'debug' {
        $compileFlags = $common + @('-O0', '-g3', '-fno-omit-frame-pointer')
        $linkFlags = @('-static', '-static-libgcc')
    }
    'analyze' {
        $compileFlags = $common + @('-O1', '-g3', '-fanalyzer', '-fno-omit-frame-pointer')
        $linkFlags = @('-static', '-static-libgcc')
    }
}

$appRes = Join-Path $objDir 'app.o'
$daemonRes = Join-Path $objDir 'daemon-resource.o'
& $windresCommand.Source -I assets -i 'assets\app.rc' -O coff -o $appRes
if ($LASTEXITCODE -ne 0) { throw 'windres failed compiling assets\app.rc' }
& $windresCommand.Source -I assets -i 'assets\daemon.rc' -O coff -o $daemonRes
if ($LASTEXITCODE -ne 0) { throw 'windres failed compiling assets\daemon.rc' }

function Build-GccTarget {
    param(
        [Parameter(Mandatory)][string[]]$Sources,
        [Parameter(Mandatory)][string]$ObjectDirectory,
        [Parameter(Mandatory)][string]$Resource,
        [Parameter(Mandatory)][string]$Output,
        [Parameter(Mandatory)][string[]]$Libraries,
        [switch]$UnicodeEntry
    )
    $objects = @()
    foreach ($sourceFile in $Sources) {
        $relative = $sourceFile.Substring($PSScriptRoot.Length).TrimStart([char[]]@([char]92,[char]47))
        $objectName = ($relative -replace '[\\/]', '__') -replace '\.c$', '.o'
        $objectPath = Join-Path $ObjectDirectory $objectName
        $compileArgs = @($compileFlags) + @('-c', $relative, '-o', $objectPath)
        & $gccCommand @compileArgs
        if ($LASTEXITCODE -ne 0) { throw "GCC C23 compile failed for $relative (exit code $LASTEXITCODE)" }
        $objects += $objectPath
    }
    $entryFlags = if ($UnicodeEntry) { @('-municode') } else { @() }
    $linkArgs = @($linkFlags) + $objects + @($Resource) + $entryFlags + @('-o', $Output) + $Libraries
    & $gccCommand @linkArgs
    if ($LASTEXITCODE -ne 0) { throw "GCC link failed for $Output (exit code $LASTEXITCODE)" }
}

$appExe = Join-Path $outDir 'winshell.exe'
$daemonExe = Join-Path $outDir 'winshelld.exe'
Write-Host "[build] GCC $versionText; C23; $Config; $($appSources.Count) shell sources" -ForegroundColor Cyan
Build-GccTarget -Sources $appSources -ObjectDirectory $objDir -Resource $appRes -Output $appExe `
    -Libraries @('-ladvapi32','-lbcrypt','-luser32','-lshell32','-lole32','-lversion') -UnicodeEntry
Write-Host "[build] daemon sources=$($daemonSources.Count)" -ForegroundColor Cyan
Build-GccTarget -Sources $daemonSources -ObjectDirectory $daemonObj -Resource $daemonRes -Output $daemonExe `
    -Libraries @('-ladvapi32','-lbcrypt','-lshell32')
Write-Host "[build] OK -> $appExe" -ForegroundColor Green
Write-Host "[build] OK -> $daemonExe" -ForegroundColor Green
