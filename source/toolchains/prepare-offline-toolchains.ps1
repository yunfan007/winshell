<#
.SYNOPSIS
    Build a complete offline media bundle for WinShell's native toolchains.
.DESCRIPTION
    Downloads PowerShell 7 and WinLibs GCC 16.2 portable archives, creates a
    Visual Studio Build Tools layout for the Rust MSVC target, and packages the
    already-installed Rust stable MSVC toolchain into a portable archive.
    This script only prepares files under its sibling offline-toolchains folder; it never
    installs software on the current PC. Lean and TeX are intentionally omitted.
#>
[CmdletBinding()]
param(
    [string]$OutputDir = '',
    [string]$SearchRoot = '',
    [switch]$SkipVisualStudioLayout,
    [switch]$CheckOnly
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if ([string]::IsNullOrWhiteSpace($OutputDir)) { $OutputDir = Join-Path $PSScriptRoot 'offline-toolchains' }
if ([string]::IsNullOrWhiteSpace($SearchRoot)) {
    $SearchRoot = (Get-Item -LiteralPath $PSScriptRoot).PSDrive.Root
    if ([string]::IsNullOrWhiteSpace($SearchRoot)) { $SearchRoot = [IO.Path]::GetPathRoot($PSScriptRoot) }
}
$OutputDir = [IO.Path]::GetFullPath($OutputDir)
$dirs = @{
    PowerShell = Join-Path $OutputDir 'powershell'
    Gcc = Join-Path $OutputDir 'gcc'
    VisualStudio = Join-Path $OutputDir 'visual-studio'
    Downloads = Join-Path $OutputDir 'downloads'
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

function Get-ToolchainInventory {
    $scanCsv = Join-Path $env:TEMP 'winshell-toolchain-scan.csv'
    if (Test-Path -LiteralPath $scanCsv) {
        Write-Host "复用已有 F 盘扫描结果：$scanCsv"
        $rows = @(Import-Csv -LiteralPath $scanCsv | ForEach-Object {
            [pscustomobject]@{ FullName=$_.FullName; Name=(Split-Path -Leaf $_.FullName); Length=[long]$_.Length; LastWriteTime=$_.LastWriteTime }
        })
        return $rows
    }
    if (-not (Test-Path -LiteralPath $SearchRoot)) { throw "搜索根目录不存在：$SearchRoot" }
    Step "递归扫描 $SearchRoot 中的已有工具链与安装介质"
    $wanted = @('pwsh.exe','cl.exe','rc.exe','rustup-init.exe','rustup.exe','rustc.exe','cargo.exe','xelatex.exe','vs_buildtools.exe','vs_setup.exe')
    $matches = [System.Collections.Generic.List[object]]::new()
    $count = 0
    Get-ChildItem -LiteralPath $SearchRoot -File -Recurse -Force -ErrorAction SilentlyContinue | ForEach-Object {
        $count++
        if (($wanted -contains $_.Name.ToLowerInvariant()) -or $_.Name -match '^(PowerShell|VS_BuildTools|rustup).*\.(msi|msixbundle|exe)$') {
            $matches.Add([pscustomobject]@{ FullName=$_.FullName; Name=$_.Name; Length=$_.Length; LastWriteTime=$_.LastWriteTime })
            Write-Host "找到：$($_.FullName)"
        }
        if (($count % 20000) -eq 0) { Write-Progress -Activity "扫描 $SearchRoot" -Status "$count 个文件，发现 $($matches.Count) 个候选项" }
    }
    Write-Progress -Activity "扫描 $SearchRoot" -Completed
    $matches | Export-Csv -LiteralPath $scanCsv -NoTypeInformation -Encoding UTF8
    return @($matches)
}

if ($CheckOnly) {
    Write-Host "离线包目录：$OutputDir"
    foreach ($dir in $dirs.Values) { Write-Host ("{0}: {1}" -f $dir,(Test-Path -LiteralPath $dir)) }
    $rustup = Get-Command rustup -ErrorAction SilentlyContinue
    if ($rustup) { & $rustup.Source toolchain list }
    if (Test-Path -LiteralPath (Join-Path $OutputDir 'manifest.json')) { Get-Content -LiteralPath (Join-Path $OutputDir 'manifest.json') }
    exit 0
}

$winget = Get-Command winget -ErrorAction SilentlyContinue
$inventory = Get-ToolchainInventory
foreach ($dir in $dirs.Values) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }

Step '下载 PowerShell 7 x64 portable ZIP'
$localPowerShellZip = $inventory | Where-Object { $_.Name -match '^PowerShell-[0-9.]+-win-x64\.zip$' } | Select-Object -First 1
if ($localPowerShellZip) {
    $powerShellPath = Join-Path $dirs.PowerShell $localPowerShellZip.Name
    Copy-Item -LiteralPath $localPowerShellZip.FullName -Destination $powerShellPath -Force
    Write-Host "复用 F 盘已有 PowerShell portable ZIP：$($localPowerShellZip.FullName)" -ForegroundColor Green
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

Step '准备 Visual Studio Build Tools 官方 bootstrapper'
$vsBootstrap = Join-Path $dirs.Downloads 'vs_BuildTools.exe'
if (-not (Test-Path -LiteralPath $vsBootstrap)) {
    $downloaded = Get-ChildItem -LiteralPath $dirs.Downloads -File -Filter '*.exe' |
        Where-Object { $_.Name -like 'Visual Studio BuildTools 2022_*.exe' } |
        Select-Object -First 1
    if ($downloaded) {
        $signature = Get-AuthenticodeSignature -LiteralPath $downloaded.FullName
        if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch 'Microsoft Corporation') {
            throw '已下载 VS 引导程序的微软签名验证失败。'
        }
        Copy-Item -LiteralPath $downloaded.FullName -Destination $vsBootstrap
    }
}
if (-not (Test-Path -LiteralPath $vsBootstrap)) {
    $localVs = $inventory | Where-Object { $_.Name -match '^vs_BuildTools.*\.exe$' } | Select-Object -First 1
    if ($localVs) {
        Copy-Item -LiteralPath $localVs.FullName -Destination $vsBootstrap -Force
        Write-Host "复用 F 盘已有 VS bootstrapper：$($localVs.FullName)" -ForegroundColor Green
    } else {
        if (-not $winget) { throw 'F 盘没有 Visual Studio 离线安装器，且准备机找不到 winget。' }
        $wingetArgs = @('download','--exact','--id','Microsoft.VisualStudio.2022.BuildTools',
            '--architecture','x64','--download-directory',$dirs.Downloads,
            '--accept-source-agreements','--accept-package-agreements','--disable-interactivity')
        & $winget.Source @wingetArgs
        if ($LASTEXITCODE -ne 0) { throw "winget 下载 Visual Studio Build Tools bootstrapper 失败：$LASTEXITCODE" }
    }
}
if (-not (Test-Path -LiteralPath $vsBootstrap)) {
    $candidate = Get-ChildItem -LiteralPath $dirs.Downloads -Filter '*.exe' -File -Recurse |
        Where-Object { $_.Name -like 'vs_BuildTools*.exe' -or $_.Name -like 'Visual Studio BuildTools 2022_*.exe' } |
        Select-Object -First 1
    if (-not $candidate) { throw "winget 没有保存 VS Build Tools bootstrapper 到 $($dirs.Downloads)" }
    Copy-Item -LiteralPath $candidate.FullName -Destination $vsBootstrap -Force
}

if (-not $SkipVisualStudioLayout) {
    Step '创建 VS Build Tools 完整离线布局（MSVC x86/x64 + Windows SDK，可能需要数 GB）'
    $layout = Join-Path $dirs.VisualStudio 'layout'
    New-Item -ItemType Directory -Path $layout -Force | Out-Null
    $layoutJsonPath = Join-Path $layout 'Layout.json'
    $layoutReady = $false
    if ((Test-Path -LiteralPath (Join-Path $layout 'vs_setup.exe')) -and (Test-Path -LiteralPath $layoutJsonPath)) {
        try {
            $layoutSpec = Get-Content -LiteralPath $layoutJsonPath -Raw | ConvertFrom-Json
            $addList = @($layoutSpec.add)
            $layoutReady = (($addList -join ';') -match 'Microsoft\.VisualStudio\.Workload\.VCTools') -and
                (($addList -join ';') -match 'Microsoft\.VisualStudio\.Component\.Windows10SDK\.19041')
        } catch { $layoutReady = $false }
    }
    if ($layoutReady) {
        Write-Host '复用现有 VS Build Tools 离线布局。' -ForegroundColor Green
    } else {
        $layoutArgs = '--layout "{0}" --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended --add Microsoft.VisualStudio.Component.Windows10SDK.19041 --lang en-US --quiet --wait' -f $layout
        $layoutProcess = Start-Process -FilePath $vsBootstrap -ArgumentList $layoutArgs -Wait -PassThru
        if ($layoutProcess.ExitCode -ne 0) { throw "Visual Studio 离线布局下载失败，退出码 $($layoutProcess.ExitCode)" }
    }
    if (-not (Test-Path -LiteralPath (Join-Path $layout 'vs_setup.exe'))) {
        throw 'VS 离线布局缺少 vs_setup.exe，不能作为完整离线安装介质。'
    }
    $layoutSpec = Get-Content -LiteralPath $layoutJsonPath -Raw | ConvertFrom-Json
    $addList = @($layoutSpec.add) -join ';'
    if ($addList -notmatch 'Microsoft\.VisualStudio\.Workload\.VCTools' -or
        $addList -notmatch 'Microsoft\.VisualStudio\.Component\.Windows10SDK\.19041') {
        throw 'Visual Studio 离线布局元数据未声明 MSVC x86/x64 与 Windows SDK 19041。'
    }
} else {
    Write-Warning '已跳过 VS 离线布局；当前输出不是完整离线包。'
}

Step '打包本机 Rust stable MSVC 离线工具链'
$rustupHome = if ($env:RUSTUP_HOME) { $env:RUSTUP_HOME } else { Join-Path $env:USERPROFILE '.rustup' }
$toolchainName = 'stable-x86_64-pc-windows-msvc'
$foundRustc = $inventory | Where-Object { $_.Name -ieq 'rustc.exe' -and $_.FullName -match '\\toolchain\\bin\\rustc\.exe$' } | Select-Object -First 1
$toolchainPath = $null
if ($foundRustc) {
    $candidateRoot = Split-Path -Parent (Split-Path -Parent $foundRustc.FullName)
    if (Test-Path -LiteralPath (Join-Path $candidateRoot 'bin\rustc.exe')) { $toolchainPath = $candidateRoot }
}
if (-not $toolchainPath) {
    $rustup = Get-Command rustup -ErrorAction SilentlyContinue
    if ($rustup) {
        $installed = & $rustup.Source toolchain list 2>$null | Out-String
        if ($installed -match '(?m)^stable-x86_64-pc-windows-msvc') {
            $toolchainPath = Join-Path $rustupHome "toolchains\$toolchainName"
        }
    }
}
if (-not $toolchainPath -or -not (Test-Path -LiteralPath (Join-Path $toolchainPath 'bin\rustc.exe'))) {
    throw 'F 盘和准备机当前用户目录中都没有可复用的 Rust stable MSVC toolchain。'
}
$rustVersion = & (Join-Path $toolchainPath 'bin\rustc.exe') --version 2>&1 | Out-String
if ($LASTEXITCODE -ne 0 -or $rustVersion -notmatch 'rustc 1\.') { throw "Rust toolchain 验证失败：$rustVersion" }
Write-Host "复用 Rust toolchain：$toolchainPath ($($rustVersion.Trim()))" -ForegroundColor Green
$rustZip = Join-Path $dirs.Rust 'rust-stable-msvc-portable.zip'
if ((Test-Path -LiteralPath $rustZip) -and (Get-Item -LiteralPath $rustZip).Length -gt 1MB) {
    Write-Host "复用已生成 Rust portable archive：$rustZip" -ForegroundColor Green
} else {
    $stage = Join-Path $dirs.Rust 'stage'
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
    New-Item -ItemType Directory -Path $stage | Out-Null
    Copy-Item -LiteralPath $toolchainPath -Destination (Join-Path $stage 'rust-toolchain') -Recurse -Force
    $rustupInit = $inventory | Where-Object { $_.Name -ieq 'rustup-init.exe' } | Select-Object -First 1
    if ($rustupInit) { Copy-Item -LiteralPath $rustupInit.FullName -Destination (Join-Path $stage 'rustup-init.exe') -Force }
    Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $rustZip -CompressionLevel Optimal
    Remove-Item -LiteralPath $stage -Recurse -Force
}

Step '生成离线包清单与校验值'
$files = Get-ChildItem -LiteralPath $OutputDir -File -Recurse | Where-Object FullName -NotLike '*\manifest.json'
    $manifest = [ordered]@{
    package = 'WinShell Offline Toolchains'
    architecture = 'x64'
    gcc = 'WinLibs GCC 16.2.0 / MinGW-w64 14 / UCRT'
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
