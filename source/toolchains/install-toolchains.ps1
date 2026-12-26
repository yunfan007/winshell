<#
.SYNOPSIS
    Install WinShell toolchains from the project's offline media bundle.
.DESCRIPTION
    This installer never uses winget or downloads from the network. Run
    prepare-offline-toolchains.ps1 on a connected PC first, then copy the whole
    offline-toolchains directory alongside this script to the target PC.
    Installs PowerShell 7 portable, WinLibs GCC 16.2 (MinGW-w64) and the
    GNU-hosted Rust toolchain (stable-x86_64-pc-windows-gnu). No Visual Studio
    / MSVC / Windows SDK component is installed or required.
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
function Get-RustCommands {
    $portable = Join-Path $env:LOCALAPPDATA 'WinShell\toolchains\rust-stable-gnu\bin'
    if ((Test-Path -LiteralPath (Join-Path $portable 'cargo.exe')) -and (Test-Path -LiteralPath (Join-Path $portable 'rustc.exe'))) {
        return @{ Cargo=(Join-Path $portable 'cargo.exe'); Rustc=(Join-Path $portable 'rustc.exe') }
    }
    $rustupHome = if ($env:RUSTUP_HOME) { $env:RUSTUP_HOME } else { Join-Path $env:USERPROFILE '.rustup' }
    $toolchains = Get-ChildItem -LiteralPath (Join-Path $rustupHome 'toolchains') -Directory -Filter 'stable-x86_64-pc-windows-gnu*' -ErrorAction SilentlyContinue
    foreach ($toolchain in $toolchains) {
        $bin = Join-Path $toolchain.FullName 'bin'
        $rustc = Join-Path $bin 'rustc.exe'
        $cargo = Join-Path $bin 'cargo.exe'
        if ((Test-Path -LiteralPath $rustc) -and (Test-Path -LiteralPath $cargo)) {
            $rustcVersion = & $rustc -vV 2>$null | Out-String
            $rustcOk = $LASTEXITCODE -eq 0
            & $cargo --version 2>$null | Out-Null
            if ($rustcOk -and $LASTEXITCODE -eq 0 -and $rustcVersion -match '(?m)^host: x86_64-pc-windows-gnu\r?$') {
                return @{ Cargo=$cargo; Rustc=$rustc }
            }
        }
    }
    # Only allow rustup proxy execution when the required GNU toolchain is
    # already installed; this avoids triggering rustup's network auto-install.
    $rustup = Get-Command rustup -ErrorAction SilentlyContinue
    $cargoCommand = Get-Command cargo -ErrorAction SilentlyContinue
    $rustcCommand = Get-Command rustc -ErrorAction SilentlyContinue
    if ($rustup -and $cargoCommand -and $rustcCommand) {
        $installed = & $rustup.Source toolchain list 2>$null | Out-String
        if ($installed -match '(?m)^stable-x86_64-pc-windows-gnu') {
            $rustcVersion = & $rustcCommand.Source -vV 2>$null | Out-String
            $rustcOk = $LASTEXITCODE -eq 0
            & $cargoCommand.Source --version 2>$null | Out-Null
            if ($rustcOk -and $LASTEXITCODE -eq 0 -and $rustcVersion -match '(?m)^host: x86_64-pc-windows-gnu\r?$') {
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
function Add-PathPrefix([string]$Dir) {
    if (-not (Test-Path -LiteralPath $Dir)) { return }
    $userPath = [Environment]::GetEnvironmentVariable('Path','User')
    $entries = @($userPath -split ';' | Where-Object { $_ })
    $entries = @($entries | Where-Object { $_ -ne $Dir })
    [Environment]::SetEnvironmentVariable('Path', ((@($Dir) + $entries) -join ';'), 'User')
    $env:PATH = $Dir + ';' + $env:PATH
}

$manifestPath = Join-Path $BundleDir 'manifest.json'
$powerShellZip = Get-ChildItem -LiteralPath (Join-Path $BundleDir 'powershell') -Filter 'PowerShell-*-win-x64.zip' -File -ErrorAction SilentlyContinue | Select-Object -First 1
$gccArchive = Join-Path $BundleDir 'gcc\winlibs-gcc-16.2.0-x64-ucrt.7z'
$sevenZipExe = Join-Path $BundleDir 'gcc\extractor\7z.exe'
$rustZip = Join-Path $BundleDir 'rust\rust-stable-gnu-portable.zip'
$missingMedia = @()
if (-not (Test-Path -LiteralPath $manifestPath)) { $missingMedia += 'manifest.json' }
if (-not $powerShellZip) { $missingMedia += 'PowerShell x64 portable ZIP' }
if (-not (Test-Path -LiteralPath $gccArchive)) { $missingMedia += 'GCC 16.2 / MinGW-w64 x64 portable archive' }
if (-not (Test-Path -LiteralPath $sevenZipExe) -or -not (Test-Path -LiteralPath (Join-Path (Split-Path -Parent $sevenZipExe) '7z.dll'))) { $missingMedia += 'Bundled 7-Zip extractor' }
if (-not (Test-Path -LiteralPath $rustZip)) { $missingMedia += 'Rust stable GNU-hosted offline archive' }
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
$rustCommands = Get-RustCommands
$needRust = -not $rustCommands

Write-Host "PowerShell 7: $(if($needPowerShell){'需要安装'}else{'已存在'})"
Write-Host "GCC 16.2 / MinGW-w64: $(if($needGcc){'需要安装'}else{'已存在'})"
Write-Host "Rust stable GNU (x86_64-pc-windows-gnu): $(if($needRust){'需要安装'}else{'已存在'})"
Write-Host 'Lean: 按当前要求不安装。'
$texStatus = Get-TeXStatus
Write-Host "TeX/XeLaTeX: $(if($texStatus.XeLaTeX -and $texStatus.Ctex){'已检测到 XeLaTeX 与 ctex.sty'}else{'未完整检测到；不会安装或更新 TeX'})"
if ($CheckOnly) { exit 0 }

if ($needPowerShell) {
    Step '安装 PowerShell 7 x64 portable ZIP 到当前用户目录'
    $installRoot = Join-Path $env:LOCALAPPDATA 'Programs\PowerShell\7'
    New-Item -ItemType Directory -Path $installRoot -Force | Out-Null
    Expand-Archive -LiteralPath $powerShellZip.FullName -DestinationPath $installRoot -Force
    $pwshExe = Join-Path $installRoot 'pwsh.exe'
    if (-not (Test-Path -LiteralPath $pwshExe)) { throw 'PowerShell ZIP 中找不到 pwsh.exe。' }
    Add-PathPrefix $installRoot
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
Add-PathPrefix $gccBin

if ($needRust) {
    Step '解压项目内 GNU 宿主 Rust 离线工具链'
    $stage = Join-Path ([IO.Path]::GetTempPath()) ('winshell-rust-offline-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $stage | Out-Null
    try {
        Expand-Archive -LiteralPath $rustZip -DestinationPath $stage -Force
        $installRoot = Join-Path $env:LOCALAPPDATA 'WinShell\toolchains\rust-stable-gnu'
        if (Test-Path -LiteralPath $installRoot) { Remove-Item -LiteralPath $installRoot -Recurse -Force }
        New-Item -ItemType Directory -Path (Split-Path -Parent $installRoot) -Force | Out-Null
        Move-Item -LiteralPath (Join-Path $stage 'rust-toolchain') -Destination $installRoot
        $bin = Join-Path $installRoot 'bin'
        Add-PathPrefix $bin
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
if (-not $rustCommands) { throw 'Rust/Cargo stable GNU 离线工具链安装后未检测到。' }
& $rustCommands.Rustc --version
if ($LASTEXITCODE -ne 0) { throw '离线 rustc 运行失败。' }
$rustHost = (& $rustCommands.Rustc -vV 2>$null | Out-String)
if ($rustHost -notmatch '(?m)^host: x86_64-pc-windows-gnu\r?$') { throw '离线 rustc 不是 GNU 宿主版本。' }
& $rustCommands.Cargo --version
if ($LASTEXITCODE -ne 0) { throw '离线 cargo 运行失败。' }
if ($BuildAfterInstall) {
    Step '构建 WinShell 主程序与安装包（GNU 工具链）'
    $buildMenu = Join-Path $SourceRoot 'build-menu.ps1'
    & $pwshExe -NoProfile -File $buildMenu -Only shell,installer -NoPause
    if ($LASTEXITCODE -ne 0) { throw "构建失败，退出码 $LASTEXITCODE" }
}
Write-Host "`n离线工具链安装与验证完成。" -ForegroundColor Green