<#
.SYNOPSIS
    Install WinShell toolchains from the project's offline media bundle.
.DESCRIPTION
    This installer never uses winget or downloads from the network. Run
    prepare-offline-toolchains.ps1 on a connected PC first, then copy the whole
    offline-toolchains directory alongside this script to the target PC.
    Lean and TeX are intentionally not installed.
#>
[CmdletBinding()]
param(
    [string]$BundleDir = '',
    [switch]$CheckOnly,
    [switch]$BuildAfterInstall
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if ([string]::IsNullOrWhiteSpace($BundleDir)) {
    $BundleDir = Join-Path $PSScriptRoot 'offline-toolchains'
}
$BundleDir = [IO.Path]::GetFullPath($BundleDir)
$SourceRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path

function Step([string]$Message) { Write-Host "`n[offline-install] $Message" -ForegroundColor Cyan }
function Test-Administrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
function Get-VsPath {
    $pf86 = ${env:ProgramFiles(x86)}
    if (-not $pf86) { $pf86 = $env:ProgramFiles }
    $vswhere = Join-Path $pf86 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere)) { return $null }
    $path = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($LASTEXITCODE -ne 0 -or -not $path) { return $null }
    return [string]$path
}
function Test-WindowsSdk {
    $pf86 = ${env:ProgramFiles(x86)}
    if (-not $pf86) { $pf86 = $env:ProgramFiles }
    $kits = Join-Path $pf86 'Windows Kits\10\bin'
    if (-not (Test-Path -LiteralPath $kits)) { return $false }
    return [bool](Get-ChildItem -LiteralPath $kits -Directory -ErrorAction SilentlyContinue |
        Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'x64\rc.exe') } | Select-Object -First 1)
}
function Get-RustCommands {
    $portable = Join-Path $env:LOCALAPPDATA 'WinShell\toolchains\rust-stable-msvc\bin'
    if ((Test-Path -LiteralPath (Join-Path $portable 'cargo.exe')) -and (Test-Path -LiteralPath (Join-Path $portable 'rustc.exe'))) {
        return @{ Cargo=(Join-Path $portable 'cargo.exe'); Rustc=(Join-Path $portable 'rustc.exe') }
    }
    $rustupHome = if ($env:RUSTUP_HOME) { $env:RUSTUP_HOME } else { Join-Path $env:USERPROFILE '.rustup' }
    $toolchains = Get-ChildItem -LiteralPath (Join-Path $rustupHome 'toolchains') -Directory -Filter 'stable-x86_64-pc-windows-msvc*' -ErrorAction SilentlyContinue
    foreach ($toolchain in $toolchains) {
        $bin = Join-Path $toolchain.FullName 'bin'
        $rustc = Join-Path $bin 'rustc.exe'
        $cargo = Join-Path $bin 'cargo.exe'
        if ((Test-Path -LiteralPath $rustc) -and (Test-Path -LiteralPath $cargo)) {
            $rustcVersion = & $rustc -vV 2>$null | Out-String
            $rustcOk = $LASTEXITCODE -eq 0
            & $cargo --version 2>$null | Out-Null
            if ($rustcOk -and $LASTEXITCODE -eq 0 -and $rustcVersion -match '(?m)^host: x86_64-pc-windows-msvc\r?$') {
                return @{ Cargo=$cargo; Rustc=$rustc }
            }
        }
    }
    # Only allow rustup proxy execution when the required toolchain is already
    # installed; this avoids triggering rustup's network auto-install path.
    $rustup = Get-Command rustup -ErrorAction SilentlyContinue
    $cargoCommand = Get-Command cargo -ErrorAction SilentlyContinue
    $rustcCommand = Get-Command rustc -ErrorAction SilentlyContinue
    if ($rustup -and $cargoCommand -and $rustcCommand) {
        $installed = & $rustup.Source toolchain list 2>$null | Out-String
        if ($installed -match '(?m)^stable-x86_64-pc-windows-msvc') {
            $rustcVersion = & $rustcCommand.Source -vV 2>$null | Out-String
            $rustcOk = $LASTEXITCODE -eq 0
            & $cargoCommand.Source --version 2>$null | Out-Null
            if ($rustcOk -and $LASTEXITCODE -eq 0 -and $rustcVersion -match '(?m)^host: x86_64-pc-windows-msvc\r?$') {
                return @{ Cargo=$cargoCommand.Source; Rustc=$rustcCommand.Source }
            }
        }
    }
    return $null
}
function Get-TeXStatus {
    $xelatex = Get-Command xelatex -ErrorAction SilentlyContinue
    $kpsewhich = Get-Command kpsewhich -ErrorAction SilentlyContinue
    $ctex = $false
    if ($kpsewhich) {
        $oldErrorActionPreference = $ErrorActionPreference
        try {
            $ErrorActionPreference = 'Continue'
            $ctexPath = & $kpsewhich.Source 'ctex.sty' 2>$null | Out-String
            $ctexExitCode = $LASTEXITCODE
        } finally { $ErrorActionPreference = $oldErrorActionPreference }
        $ctex = ($ctexExitCode -eq 0) -and -not [string]::IsNullOrWhiteSpace($ctexPath)
    }
    return @{ XeLaTeX=[bool]$xelatex; Ctex=[bool]$ctex }
}

$manifestPath = Join-Path $BundleDir 'manifest.json'
$powerShellZip = Get-ChildItem -LiteralPath (Join-Path $BundleDir 'powershell') -Filter 'PowerShell-*-win-x64.zip' -File -ErrorAction SilentlyContinue | Select-Object -First 1
$gccArchive = Join-Path $BundleDir 'gcc\winlibs-gcc-16.2.0-x64-ucrt.7z'
$sevenZipExe = Join-Path $BundleDir 'gcc\extractor\7z.exe'
$vsSetup = Join-Path $BundleDir 'visual-studio\layout\vs_setup.exe'
$rustZip = Join-Path $BundleDir 'rust\rust-stable-msvc-portable.zip'
$missingMedia = @()
if (-not (Test-Path -LiteralPath $manifestPath)) { $missingMedia += 'manifest.json' }
if (-not $powerShellZip) { $missingMedia += 'PowerShell x64 portable ZIP' }
if (-not (Test-Path -LiteralPath $gccArchive)) { $missingMedia += 'GCC 16.2 / MinGW-w64 x64 portable archive' }
if (-not (Test-Path -LiteralPath $sevenZipExe) -or -not (Test-Path -LiteralPath (Join-Path (Split-Path -Parent $sevenZipExe) '7z.dll'))) { $missingMedia += 'Bundled 7-Zip extractor' }
if (-not (Test-Path -LiteralPath $vsSetup)) { $missingMedia += 'Visual Studio MSVC/Windows SDK offline layout' }
if (-not (Test-Path -LiteralPath $rustZip)) { $missingMedia += 'Rust stable MSVC offline archive' }
if ($missingMedia.Count) {
    throw "离线包不完整，缺少：$($missingMedia -join ', ')。请在联网电脑运行 prepare-offline-toolchains.ps1。"
}

Step '验证离线包 SHA-256 清单'
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
foreach ($item in $manifest.files) {
    $path = Join-Path $BundleDir $item.path
    if (-not (Test-Path -LiteralPath $path)) { throw "离线包文件缺失：$($item.path)" }
    $actual = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
    if ($actual -ne $item.sha256) { throw "离线包校验失败：$($item.path)" }
}

function Get-PwshMajor([string]$Executable) {
    if (-not $Executable -or -not (Test-Path -LiteralPath $Executable)) { return 0 }
    $output = & $Executable -NoLogo -NoProfile -NonInteractive -Command '$PSVersionTable.PSVersion.Major' 2>$null
    if ($LASTEXITCODE -ne 0) { return 0 }
    $major = 0
    if ([int]::TryParse(([string]$output).Trim(),[ref]$major)) { return $major }
    return 0
}
$pwshCommand = Get-Command pwsh -ErrorAction SilentlyContinue
$pwshExe = if ($pwshCommand) { $pwshCommand.Source } else { $null }
$pwshMajor = Get-PwshMajor $pwshExe
$needPowerShell = $pwshMajor -lt 7
$gccRoot = Join-Path $env:LOCALAPPDATA 'WinShell\toolchains\gcc'
$gccBin = Join-Path $gccRoot 'mingw64\bin'
$gccExe = Join-Path $gccBin 'gcc.exe'
$windresExe = Join-Path $gccBin 'windres.exe'
$gccVersion = if (Test-Path -LiteralPath $gccExe) { & $gccExe --version 2>$null | Select-Object -First 1 } else { '' }
$needGcc = -not (Test-Path -LiteralPath $gccExe) -or -not (Test-Path -LiteralPath $windresExe) -or $gccVersion -notmatch '16\.2\.'
$vsPath = Get-VsPath
$needVs = -not $vsPath -or -not (Test-WindowsSdk)
$rustCommands = Get-RustCommands
$needRust = -not $rustCommands

Write-Host "PowerShell 7: $(if($needPowerShell){'需要安装'}else{'已存在'})"
Write-Host "GCC 16.2 / MinGW-w64: $(if($needGcc){'需要安装'}else{'已存在'})"
Write-Host "MSVC + Windows SDK: $(if($needVs){'需要安装'}else{'已存在'})"
Write-Host "Rust stable MSVC: $(if($needRust){'需要安装'}else{'已存在'})"
Write-Host 'Lean: 按当前要求不安装。'
$texStatus = Get-TeXStatus
Write-Host "TeX/XeLaTeX: $(if($texStatus.XeLaTeX -and $texStatus.Ctex){'已检测到 XeLaTeX 与 ctex.sty'}else{'未完整检测到；不会安装或更新 TeX'})"
if ($CheckOnly) { exit 0 }
if ($needVs -and -not (Test-Administrator)) {
    throw 'Visual Studio Build Tools 离线安装需要管理员权限。请以管理员身份打开 PowerShell 后重跑。'
}

if ($needPowerShell) {
    Step '安装 PowerShell 7 x64 portable ZIP 到当前用户目录'
    $installRoot = Join-Path $env:LOCALAPPDATA 'Programs\PowerShell\7'
    New-Item -ItemType Directory -Path $installRoot -Force | Out-Null
    Expand-Archive -LiteralPath $powerShellZip.FullName -DestinationPath $installRoot -Force
    $pwshExe = Join-Path $installRoot 'pwsh.exe'
    if (-not (Test-Path -LiteralPath $pwshExe)) { throw 'PowerShell ZIP 中找不到 pwsh.exe。' }
    $userPath = [Environment]::GetEnvironmentVariable('Path','User')
    $entries = @($userPath -split ';' | Where-Object { $_ })
    if ($entries -notcontains $installRoot) { [Environment]::SetEnvironmentVariable('Path',(($entries + $installRoot) -join ';'),'User') }
    $env:PATH = $installRoot + ';' + $env:PATH
}

if ($needGcc) {
    Step '部署 GCC 16.2 / MinGW-w64 portable toolchain'
    if (Test-Path -LiteralPath $gccRoot) { Remove-Item -LiteralPath $gccRoot -Recurse -Force }
    New-Item -ItemType Directory -Path $gccRoot -Force | Out-Null
    & $sevenZipExe x $gccArchive "-o$gccRoot" -y -bd
    if ($LASTEXITCODE -ne 0) { throw "GCC archive extraction failed with 7-Zip exit code $LASTEXITCODE" }
    if (-not (Test-Path -LiteralPath $gccExe) -or -not (Test-Path -LiteralPath $windresExe)) {
        throw 'GCC archive does not contain mingw64/bin/gcc.exe and windres.exe.'
    }
}
if (Test-Path -LiteralPath $gccBin) {
    if (($env:PATH -split ';') -notcontains $gccBin) { $env:PATH = $gccBin + ';' + $env:PATH }
    $userPath = [Environment]::GetEnvironmentVariable('Path','User')
    $entries = @($userPath -split ';' | Where-Object { $_ })
    if ($entries -notcontains $gccBin) { [Environment]::SetEnvironmentVariable('Path',(($entries + $gccBin) -join ';'),'User') }
}

if ($needVs) {
    Step '从项目内 VS Build Tools 离线布局安装 MSVC 与 Windows SDK'
    & $vsSetup --wait --passive --norestart --noweb `
        --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended `
        --add Microsoft.VisualStudio.Component.Windows10SDK.19041
    if ($LASTEXITCODE -ne 0) { throw "Visual Studio 离线安装失败，退出码 $LASTEXITCODE" }
}

if ($needRust) {
    Step '解压项目内 Rust stable MSVC 离线工具链'
    $stage = Join-Path ([IO.Path]::GetTempPath()) ('winshell-rust-offline-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $stage | Out-Null
    try {
        Expand-Archive -LiteralPath $rustZip -DestinationPath $stage -Force
        $installRoot = Join-Path $env:LOCALAPPDATA 'WinShell\toolchains\rust-stable-msvc'
        if (Test-Path -LiteralPath $installRoot) { Remove-Item -LiteralPath $installRoot -Recurse -Force }
        New-Item -ItemType Directory -Path (Split-Path -Parent $installRoot) -Force | Out-Null
        Move-Item -LiteralPath (Join-Path $stage 'rust-toolchain') -Destination $installRoot
        $bin = Join-Path $installRoot 'bin'
        $userPath = [Environment]::GetEnvironmentVariable('Path','User')
        $entries = @($userPath -split ';' | Where-Object { $_ })
        if ($entries -notcontains $bin) {
            [Environment]::SetEnvironmentVariable('Path',(($entries + $bin) -join ';'),'User')
        }
        $env:PATH = $bin + ';' + $env:PATH
        $rustc = Join-Path $bin 'rustc.exe'
        $cargo = Join-Path $bin 'cargo.exe'
        if (-not (Test-Path -LiteralPath $rustc) -or -not (Test-Path -LiteralPath $cargo)) {
            throw 'Rust 离线归档中缺少 rustc.exe 或 cargo.exe。'
        }
    } finally { Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue }
}

Step '复核工具链状态'
$pwshCommand = Get-Command pwsh -ErrorAction SilentlyContinue
$pwshExe = if ($pwshCommand) { $pwshCommand.Source } else { Join-Path $env:LOCALAPPDATA 'Programs\PowerShell\7\pwsh.exe' }
$pwshMajor = Get-PwshMajor $pwshExe
$gccCommand = Get-Command gcc.exe -ErrorAction SilentlyContinue
$windresCommand = Get-Command windres.exe -ErrorAction SilentlyContinue
$gccTarget = if ($gccCommand) { (& $gccCommand.Source -dumpmachine 2>$null | Out-String).Trim() } else { '' }
$rustCommands = Get-RustCommands
if ($pwshMajor -lt 7) { throw 'PowerShell 7 安装后未检测到。' }
if (-not $gccCommand -or -not $windresCommand -or $gccTarget -notmatch '^x86_64-w64-mingw32') { throw "GCC 16.2 / windres 安装后验证失败，target='$gccTarget'。" }
if (-not (Get-VsPath) -or -not (Test-WindowsSdk)) { throw 'MSVC/Windows SDK 安装后未检测到。' }
if (-not $rustCommands) { throw 'Rust/Cargo stable MSVC 离线工具链安装后未检测到。' }
& $rustCommands.Rustc --version
if ($LASTEXITCODE -ne 0) { throw '离线 rustc 运行失败。' }
& $rustCommands.Cargo --version
if ($LASTEXITCODE -ne 0) { throw '离线 cargo 运行失败。' }
if ($BuildAfterInstall) {
    $cargo = [pscustomobject]@{ Source=$rustCommands.Cargo }
    Step '构建 WinShell C 主程序与守护进程'
    & $pwshExe -NoProfile -File (Join-Path $SourceRoot 'build.ps1')
    if ($LASTEXITCODE -ne 0) { throw "C 构建失败，退出码 $LASTEXITCODE" }
    Step '构建 Rust 安装器'
    Push-Location (Join-Path $SourceRoot 'installer')
    try { & $cargo.Source build --release --locked; if ($LASTEXITCODE -ne 0) { throw "Rust 构建失败，退出码 $LASTEXITCODE" } }
    finally { Pop-Location }
}
Write-Host "`n离线工具链安装与验证完成。" -ForegroundColor Green
