<#
.SYNOPSIS
    Build a complete offline media bundle for WinShell's GCC-based toolchains.
.DESCRIPTION
    Downloads PowerShell 7 and WinLibs GCC 16.2 portable archives, bundles the
    7-Zip extractor, and packages the already-installed GNU-hosted Rust
    toolchain (stable-x86_64-pc-windows-gnu) into a portable archive.
    No Visual Studio / MSVC / Windows SDK component is downloaded or packaged.
    This script only prepares files under its sibling offline-toolchains folder;
    it never installs software on the current PC. Lean and TeX are omitted.
#>
[CmdletBinding()]
param(
    [string]$OutputDir = '',
    [string]$RustToolchainPath = '',
    [switch]$CheckOnly
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if ([string]::IsNullOrWhiteSpace($OutputDir)) { $OutputDir = Join-Path $PSScriptRoot 'offline-toolchains' }
$OutputDir = [IO.Path]::GetFullPath($OutputDir)
$dirs = @{
    PowerShell = Join-Path $OutputDir 'powershell'
    Gcc = Join-Path $OutputDir 'gcc'
    Rust = Join-Path $OutputDir 'rust'
}

function Step([string]$Message) { Write-Host "`n[offline] $Message" -ForegroundColor Cyan }
function Require-Command([string]$Name) {
    $command = Get-Command $Name -ErrorAction SilentlyContinue
    if (-not $command) { throw "缺少所需命令：$Name" }
    return $command
}
function Download-Verified([string]$Url, [string]$Path, [string]$Sha256 = '', [long]$ExpectedLength = 0) {
    if ((Test-Path -LiteralPath $Path) -and (Get-Item -LiteralPath $Path).Length -gt 1MB) {
        $size = (Get-Item -LiteralPath $Path).Length
        $lengthOk = ($ExpectedLength -le 0 -or $size -eq $ExpectedLength)
        # An incomplete transfer is resumable; only verify its hash when its
        # expected full byte length has arrived.
        $hashOk = (-not $Sha256 -or ($ExpectedLength -gt 0 -and $size -lt $ExpectedLength) -or
            (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -eq $Sha256.ToUpperInvariant())
        if ($lengthOk -and $hashOk) {
            Write-Host "复用已有文件：$Path" -ForegroundColor Green
            return
        }
        if (($ExpectedLength -gt 0 -and $size -gt $ExpectedLength) -or
            ($ExpectedLength -gt 0 -and $size -eq $ExpectedLength -and $Sha256 -and -not $hashOk)) {
            Remove-Item -LiteralPath $Path -Force
        }
    }
    $curl = Require-Command 'curl.exe'
    $downloadUrl = $Url
    try {
        $head = Invoke-WebRequest -Uri $Url -Method Head -MaximumRedirection 5 -TimeoutSec 60
        $resolved = $head.BaseResponse.RequestMessage.RequestUri.AbsoluteUri
        if ($resolved -like 'https://release-assets.githubusercontent.com/*') { $downloadUrl = $resolved }
    } catch { Write-Warning "无法预解析下载链接，curl 将跟随重定向：$($_.Exception.Message)" }
    & $curl.Source --fail --location --retry 5 --retry-all-errors --retry-delay 5 `
        --continue-at - --speed-limit 1024 --speed-time 180 --connect-timeout 30 `
        --max-time 14400 --output $Path $downloadUrl
    if ($LASTEXITCODE -ne 0) { throw "下载失败（curl $LASTEXITCODE）：$Url" }
    if ($Sha256) {
        $actual = (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
        if ($actual -ne $Sha256.ToUpperInvariant()) { Remove-Item -LiteralPath $Path -Force; throw "SHA-256 不匹配：$Path" }
    }
}

if ($CheckOnly) {
    Write-Host "离线包目录：$OutputDir"
    foreach ($dir in $dirs.Values) { Write-Host ("{0}: {1}" -f $dir,(Test-Path -LiteralPath $dir)) }
    $rustup = Get-Command rustup -ErrorAction SilentlyContinue
    if ($rustup) { & $rustup.Source toolchain list }
    if (Test-Path -LiteralPath (Join-Path $OutputDir 'manifest.json')) { Get-Content -LiteralPath (Join-Path $OutputDir 'manifest.json') }
    exit 0
}

foreach ($dir in $dirs.Values) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }

Step '下载 PowerShell 7 x64 portable ZIP'
$existingPs = Get-ChildItem -LiteralPath $dirs.PowerShell -Filter 'PowerShell-*-win-x64.zip' -File -ErrorAction SilentlyContinue | Select-Object -First 1
if ($existingPs) {
    $powerShellPath = $existingPs.FullName
    Write-Host "复用已有 PowerShell portable ZIP：$powerShellPath" -ForegroundColor Green
} else {
    $release = Invoke-RestMethod -Uri 'https://api.github.com/repos/PowerShell/PowerShell/releases/latest' -TimeoutSec 60
    if ($release.prerelease) { throw 'PowerShell API 返回了预发布版，拒绝打包。' }
    $psZip = $release.assets | Where-Object { $_.name -match '^PowerShell-[0-9.]+-win-x64\.zip$' } | Select-Object -First 1
    if (-not $psZip) { throw '官方 PowerShell release 中找不到 x64 portable ZIP。' }
    $powerShellPath = Join-Path $dirs.PowerShell $psZip.name
    $hash = ''
    if ($psZip.digest -match '^sha256:(?<hash>[0-9a-fA-F]{64})$') { $hash = $Matches.hash }
    Download-Verified -Url $psZip.browser_download_url -Path $powerShellPath -Sha256 $hash -ExpectedLength ([long]$psZip.size)
}

Step '下载 GCC 16.2 / MinGW-w64 14 / UCRT C23 工具链'
$gccZip = Join-Path $dirs.Gcc 'winlibs-gcc-16.2.0-x64-ucrt.7z'
Download-Verified `
    -Url 'https://mirror4.lzu.edu.cn/github-release/brechtsanders/winlibs_mingw/LatestRelease/winlibs-x86_64-posix-seh-gcc-16.2.0-mingw-w64ucrt-14.0.0-r3.7z' `
    -Path $gccZip `
    -Sha256 'DB014A73B71907C6C778FD1C938056CDDCAE9023F89F8DFFF7783D9E45BAF975'
Step '随离线介质打包 7-Zip CLI 解压器'
$extractorDir = Join-Path $dirs.Gcc 'extractor'
New-Item -ItemType Directory -Path $extractorDir -Force | Out-Null
$sevenZipRoot = Join-Path $env:ProgramFiles '7-Zip'
foreach ($fileName in @('7z.exe','7z.dll','License.txt')) {
    $from = Join-Path $sevenZipRoot $fileName
    if (-not (Test-Path -LiteralPath $from)) { throw "准备机缺少 7-Zip 组件：$from" }
    Copy-Item -LiteralPath $from -Destination (Join-Path $extractorDir $fileName) -Force
}

Step '打包本机 GNU 宿主 Rust 工具链（stable-x86_64-pc-windows-gnu）'
$toolchainName = 'stable-x86_64-pc-windows-gnu'
if ([string]::IsNullOrWhiteSpace($RustToolchainPath)) {
    $rustupHome = if ($env:RUSTUP_HOME) { $env:RUSTUP_HOME } else { Join-Path $env:USERPROFILE '.rustup' }
    $RustToolchainPath = Join-Path $rustupHome "toolchains\$toolchainName"
}
$rustcExe = Join-Path $RustToolchainPath 'bin\rustc.exe'
if (-not (Test-Path -LiteralPath $rustcExe)) {
    throw "找不到 GNU 宿主 Rust 工具链：$RustToolchainPath。请先运行：rustup toolchain install $toolchainName --profile minimal"
}
$rustVersion = & $rustcExe -vV 2>&1 | Out-String
if ($LASTEXITCODE -ne 0 -or $rustVersion -notmatch '(?m)^host: x86_64-pc-windows-gnu\r?$') {
    throw "Rust 工具链不是 GNU 宿主版本（需要 host: x86_64-pc-windows-gnu）：$rustVersion"
}
Write-Host "复用 Rust GNU toolchain：$RustToolchainPath" -ForegroundColor Green
Write-Host (($rustVersion -split "`r?`n" | Where-Object { $_ -match '^(rustc|release|host):' }) -join '  ')
$rustZip = Join-Path $dirs.Rust 'rust-stable-gnu-portable.zip'
if ((Test-Path -LiteralPath $rustZip) -and (Get-Item -LiteralPath $rustZip).Length -gt 1MB) {
    Write-Host "复用已生成 Rust portable archive：$rustZip" -ForegroundColor Green
} else {
    $stage = Join-Path $dirs.Rust 'stage'
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
    New-Item -ItemType Directory -Path $stage | Out-Null
    try {
        Copy-Item -LiteralPath $RustToolchainPath -Destination (Join-Path $stage 'rust-toolchain') -Recurse -Force
        Compress-Archive -Path (Join-Path $stage 'rust-toolchain') -DestinationPath $rustZip -CompressionLevel Optimal -Force
    } finally {
        Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue
    }
}

Step '清理已废弃的 MSVC / Visual Studio 离线内容'
foreach ($legacy in @('visual-studio', 'downloads')) {
    $legacyPath = Join-Path $OutputDir $legacy
    if (Test-Path -LiteralPath $legacyPath) {
        Remove-Item -LiteralPath $legacyPath -Recurse -Force
        Write-Host "已移除：$legacyPath" -ForegroundColor Yellow
    }
}
$legacyRust = Join-Path $dirs.Rust 'rust-stable-msvc-portable.zip'
if (Test-Path -LiteralPath $legacyRust) {
    Remove-Item -LiteralPath $legacyRust -Force
    Write-Host "已移除：$legacyRust" -ForegroundColor Yellow
}

Step '生成离线包清单与校验值'
$files = Get-ChildItem -LiteralPath $OutputDir -File -Recurse | Where-Object FullName -NotLike '*\manifest.json'
$manifest = [ordered]@{
    package = 'WinShell Offline Toolchains'
    architecture = 'x64'
    gcc = 'WinLibs GCC 16.2.0 / MinGW-w64 14 / UCRT'
    rust = 'stable-x86_64-pc-windows-gnu (portable, GNU-hosted)'
    createdUtc = [DateTime]::UtcNow.ToString('o')
    lean = 'omitted by request'
    tex = 'omitted; use the existing local installation'
    files = @($files | ForEach-Object {
        [ordered]@{ path = $_.FullName.Substring($OutputDir.Length).TrimStart('\'); bytes = $_.Length; sha256 = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash }
    })
}
$manifest | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $OutputDir 'manifest.json') -Encoding utf8
Write-Host "`n离线介质已准备：$OutputDir" -ForegroundColor Green
Write-Host '将整个 toolchains 文件夹复制到目标电脑；安装脚本与 offline-toolchains 介质目录已放在一起。'