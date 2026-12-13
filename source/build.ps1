#requires -Version 7.0
<#
  WinShell build script.
  Usage:
    pwsh -File .\build.ps1              # release build  -> build\winshell.exe
    pwsh -File .\build.ps1 -Config asan # asan build     -> build\asan\winshell.exe
    pwsh -File .\build.ps1 -Config debug
#>
[CmdletBinding()]
param(
    [ValidateSet('release', 'debug', 'asan')]
    [string]$Config = 'release',
    # x64 for normal builds; asan needs the x86 toolchain on this machine because
    # only the 32-bit AddressSanitizer runtime ships with the installed MSVC
    [ValidateSet('x64', 'x86')]
    [string]$Arch = 'x64',
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'

# 以脚本目录为唯一锚点，后续全部使用相对路径；项目换位置、盘符或用户名
# 都不需要改构建脚本。
Set-Location -LiteralPath $PSScriptRoot

# ---------------------------------------------------------------- toolchain
# vswhere 的安装位置由 Windows 环境变量决定，不写死系统盘路径。
$programFilesX86 = ${env:ProgramFiles(x86)}
if (-not $programFilesX86) { $programFilesX86 = $env:ProgramFiles }
$vswhere = Join-Path $programFilesX86 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere)) { throw "vswhere not found: $vswhere" }
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { throw 'MSVC x64 toolset not installed' }
if ($Config -eq 'asan' -and $Arch -eq 'x64') { $Arch = 'x86' }   # x64 ASan runtime not installed
$vcvarsRel = if ($Arch -eq 'x86') { 'VC\Auxiliary\Build\vcvars32.bat' } else { 'VC\Auxiliary\Build\vcvars64.bat' }
$vcvars = Join-Path $vsPath $vcvarsRel
if (-not (Test-Path -LiteralPath $vcvars)) { throw "vcvars not found: $vcvars" }

if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    # import the environment that vcvars64.bat prepares
    $envDump = cmd /c "`"$vcvars`" >nul 2>&1 && set"
    foreach ($line in $envDump) {
        if ($line -match '^([^=]+)=(.*)$') {
            Set-Item -Path ("env:" + $matches[1]) -Value $matches[2]
        }
    }
}
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) { throw 'cl.exe still unavailable after vcvars import' }

# ------------------------------------------------------------------ resource
# rc.exe ships with the Windows SDK, not with MSVC; vcvars already told us where
# the SDK lives, and the fallback scan keeps the build working if that changes.
function Find-Rc {
    if ($env:WindowsSdkBinPath) {
        $cand = Join-Path $env:WindowsSdkBinPath 'x64\rc.exe'
        if (Test-Path -LiteralPath $cand) { return $cand }
    }
    $kits = Join-Path $programFilesX86 'Windows Kits\10\bin'
    if (Test-Path -LiteralPath $kits) {
        $rc = Get-ChildItem -LiteralPath $kits -Recurse -Filter rc.exe -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match '\\x64\\rc\.exe$' } |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($rc) { return $rc.FullName }
    }
    return $null
}

# ---------------------------------------------------------------- layout
$outDir = if ($Config -eq 'release' -and $Arch -eq 'x64') { 'build' } else { Join-Path 'build' "$Config-$Arch" }
$objDir = Join-Path $outDir 'obj'
if ($Clean -and (Test-Path -LiteralPath $outDir)) { Remove-Item -LiteralPath $outDir -Recurse -Force }
New-Item -ItemType Directory -Force -Path $objDir > $null

$allSources = Get-ChildItem -LiteralPath 'src' -Recurse -Filter *.c |
    Sort-Object FullName | Select-Object -ExpandProperty FullName
if (-not $allSources) { throw 'no C sources found under src\' }
# the daemon has its own main() and links its own executable
$sources = $allSources | Where-Object { $_ -notmatch '\\src\\daemon\\' }
$daemonSources = @($allSources | Where-Object { $_ -match '\\src\\daemon\\' }) +
    @($allSources | Where-Object { $_ -match '\\src\\wire\\' })

$common = @(
    '/nologo', '/std:c11', '/utf-8', '/W4', '/permissive-',
    '/D_CRT_SECURE_NO_WARNINGS', '/D_CRT_NONSTDC_NO_DEPRECATE',
    '/Iinclude',
    '/DWIN32_LEAN_AND_MEAN', '/DUNICODE', '/D_UNICODE',
    '/external:W0', '/wd4100'
)
switch ($Config) {
    'release' { $flags = $common + @('/O2', '/MD', '/GL', '/GS', '/guard:cf') ; $linkFlags = @('/LTCG', '/OPT:REF', '/OPT:ICF') }
    'debug'   { $flags = $common + @('/Od', '/MDd', '/Zi', '/RTC1') ; $linkFlags = @('/DEBUG') }
    'asan'    { $flags = $common + @('/Od', '/MD', '/Zi', '/fsanitize=address') ; $linkFlags = @('/DEBUG', '/INCREMENTAL:NO') }
}

$exe = Join-Path $outDir 'winshell.exe'
$libs = @('advapi32.lib', 'bcrypt.lib', 'user32.lib', 'shell32.lib', 'ole32.lib', 'version.lib')

# icon + version block for both images; a missing rc.exe is a hard error because
# an iconless release build would silently ship without an icon
$rc = Find-Rc
if (-not $rc) { throw 'rc.exe not found (install the Windows SDK, or set WindowsSdkBinPath)' }
$appRes = Join-Path $objDir 'app.res'
$daemonRes = Join-Path $objDir 'daemon.res'
& $rc /nologo /fo $appRes 'assets\app.rc'
if ($LASTEXITCODE -ne 0) { throw "rc.exe failed on assets\\app.rc" }
& $rc /nologo /fo $daemonRes 'assets\daemon.rc'
if ($LASTEXITCODE -ne 0) { throw "rc.exe failed on assets\\daemon.rc" }

Write-Host "[build] config=$Config arch=$Arch  sources=$($sources.Count)  out=$exe" -ForegroundColor Cyan
$clArgs = @() + $flags + @("/Fo$objDir\\") + $sources + @("/Fe:$exe") + @('/link') + $linkFlags + $appRes + $libs
& cl.exe @clArgs
if ($LASTEXITCODE -ne 0) { throw "build failed with exit code $LASTEXITCODE" }
if ($Config -eq 'asan') {
    # the dynamic ASan runtime must sit next to the executable
    $dll = Get-ChildItem -Path (Join-Path $vsPath 'VC\Tools\MSVC') -Recurse -Filter 'clang_rt.asan_dynamic-i386.dll' -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($dll) { Copy-Item -LiteralPath $dll.FullName -Destination $outDir -Force }
    else { Write-Warning 'clang_rt.asan_dynamic-i386.dll not found; copy it next to the exe manually' }
}
$daemonExe = Join-Path $outDir 'winshelld.exe'
$daemonObj = Join-Path $objDir 'daemon'
New-Item -ItemType Directory -Force -Path $daemonObj > $null
Write-Host "[build] daemon sources=$($daemonSources.Count) -> $daemonExe" -ForegroundColor Cyan
$daemonArgs = @() + $flags + @("/Fo$daemonObj\\") + $daemonSources + @("/Fe:$daemonExe") +
    @('/link') + $linkFlags + @($daemonRes) + @('advapi32.lib', 'bcrypt.lib', 'shell32.lib')
& cl.exe @daemonArgs
if ($LASTEXITCODE -ne 0) { throw "daemon build failed with exit code $LASTEXITCODE" }

Write-Host "[build] ok -> $exe" -ForegroundColor Green
Write-Host "[build] ok -> $daemonExe" -ForegroundColor Green
