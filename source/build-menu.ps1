# 说明：这里故意不写 #requires -Version 7.0。双击 .ps1 时 Windows 往往用
# PowerShell 5.1 启动；#requires 会在任何代码执行前直接拒绝运行，导致看起来
# “所有组件都编译不了”。参数解析完成后如果发现版本过低，脚本会自己用 pwsh 7
# 重新启动，这样菜单、-All 和 -Only 在两种启动方式下行为一致。
<#
.SYNOPSIS
    WinShell 交互式构建中心。

.DESCRIPTION
    默认启动键盘菜单，可以单独勾选主程序、安装包、说明书和 Lean 证明，
    也可以一次全选并生成安装包。菜单支持方向键、空格、数字键和快捷键。

    自动化用法（不进入菜单）：
        pwsh -NoProfile -File .\build-menu.ps1 -All
        pwsh -NoProfile -File .\build-menu.ps1 -Only shell,installer
        pwsh -NoProfile -File .\build-menu.ps1 -Only manual -Config release

.PARAMETER All
    非交互模式：构建全部组件。等价于在菜单中按 A 后回车。

.PARAMETER Only
    非交互模式：只构建指定组件。可取值 shell、installer、manual、proof，
    多个值用逗号分隔。选择 installer 时会自动补上 shell。

.PARAMETER Config
    C 主程序构建配置：release、debug、analyze。默认 release。
    安装包只支持 release/x64；选择其它配置时安装包会自动取消。

.PARAMETER NoPause
    构建结束后不等待按键，适合 CI 或脚本调用。

.EXAMPLE
    pwsh -NoProfile -File .\build-menu.ps1
    启动交互菜单。

.EXAMPLE
    pwsh -NoProfile -File .\build-menu.ps1 -All
    编译 C 主程序与守护进程、生成安装包、编译 PDF、构建 Lean 证明。
#>
[CmdletBinding()]
param(
    [switch]$All,

    [string[]]$Only,

    [ValidateSet('release', 'debug', 'analyze')]
    [string]$Config = 'release',

    [switch]$NoPause
)

# Windows PowerShell 5.1 能解析本脚本，但没有这里需要的控制台与路径行为。
# 保留参数并转交给 pwsh 7，而不是让用户记住必须从“PowerShell 7”图标启动。
if ($PSVersionTable.PSVersion.Major -lt 7) {
    $pwsh = Get-Command pwsh -ErrorAction SilentlyContinue
    if (-not $pwsh) {
        throw 'Build Center 需要 PowerShell 7（pwsh）。请安装 PowerShell 7 后重试。'
    }

    $forward = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $PSCommandPath)
    if ($All) { $forward += '-All' }
    if ($Only) { $forward += @('-Only', ($Only -join ',')) }
    if ($Config) { $forward += @('-Config', $Config) }
    if ($NoPause) { $forward += '-NoPause' }

    & $pwsh.Source @forward
    exit $LASTEXITCODE
}

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# 所有路径都相对于脚本所在目录。先把工作目录固定到 source\，后面的构建、
# 复制、清理只写相对路径，项目被移动到任何位置都不需要改脚本。
Set-Location -LiteralPath $PSScriptRoot
$script:Root        = '.'
$script:DistDir     = '..\build'
$script:ManualDir   = 'tex\manual'
$script:InstallerDir = 'installer'
$script:ProofDir    = 'proof'
$script:Version     = '1.2.0'
$script:Status      = ''
$script:Results     = @()
$script:MenuCursor  = 0

# ---------------------------------------------------------------------------
# 小工具
# ---------------------------------------------------------------------------

function Test-CommandExists {
    param([Parameter(Mandatory)][string]$Name)
    return [bool](Get-Command $Name -ErrorAction SilentlyContinue)
}

function Test-GccAvailable {
    if (Get-Command gcc.exe,x86_64-w64-mingw32-gcc.exe -ErrorAction SilentlyContinue) { return $true }
    $portable = Join-Path $env:LOCALAPPDATA 'WinShell\toolchains\gcc\mingw64\bin\gcc.exe'
    return (Test-Path -LiteralPath $portable)
}

function Get-PwshPath {
    $pwsh = Get-Command pwsh -ErrorAction SilentlyContinue
    if ($pwsh) { return $pwsh.Source }
    return $null
}

function Invoke-Native {
    <#
      运行外部程序，把它的 stdout/stderr 逐行写到控制台，只把退出码作为返回值。
      这样调用方不会把 cargo / lake / 子 pwsh 的输出误当成函数返回值。
    #>
    param(
        [Parameter(Mandatory)][string]$FilePath,
        [string[]]$Arguments = @(),
        [string]$WorkingDirectory = $script:Root
    )

    Push-Location $WorkingDirectory
    try {
        $output = & $FilePath @Arguments 2>&1
        $code = $LASTEXITCODE
    } finally {
        Pop-Location
    }

    if ($null -ne $output) {
        foreach ($line in $output) { Write-Host $line }
    }
    return $code
}

function Write-Rule {
    param([ConsoleColor]$Color = 'DarkGray')
    $width = 74
    try {
        if ([Console]::WindowWidth -gt 10) {
            $width = [Math]::Min(74, [Console]::WindowWidth - 4)
        }
    } catch { }
    Write-Host ('  ' + ('-' * [Math]::Max(10, $width - 2))) -ForegroundColor $Color
}

function Write-Step {
    param([string]$Title)
    Write-Host ''
    Write-Host "  == $Title ==" -ForegroundColor Cyan
    Write-Rule
}

function Get-InstallerVersion {
    $cargo = Join-Path $script:InstallerDir 'Cargo.toml'
    if (Test-Path -LiteralPath $cargo) {
        $text = Get-Content -LiteralPath $cargo -Raw
        if ($text -match '(?m)^\s*version\s*=\s*"([^"]+)"') { return $Matches[1] }
    }
    return $script:Version
}

function Get-ShellOutputDir {
    if ($Config -eq 'release') { return 'build' }
    $arch = 'x64'
    return (Join-Path 'build' "$Config-$arch")
}

function Get-ConfigLabel {
    $arch = 'x64'
    return "$Config / $arch"
}

function Test-InstallerConfig {
    return ($Config -eq 'release')
}

# ---------------------------------------------------------------------------
# 菜单模型
# ---------------------------------------------------------------------------

function New-MenuItems {
    return @(
        [pscustomobject]@{
            Key      = 'shell'
            Number   = '1'
            Title    = '主程序 winshell.exe + winshelld.exe'
            Hint     = 'C23 / GCC 16+ MinGW-w64；生成 shell 与 SYSTEM 提权守护进程'
            Selected = $true
        }
        [pscustomobject]@{
            Key      = 'installer'
            Number   = '2'
            Title    = '安装包 winshell-<version>-setup.exe'
            Hint     = 'GNU Rust + egui；内嵌上面两个 exe，仅 release/x64'
            Selected = $false
        }
        [pscustomobject]@{
            Key      = 'manual'
            Number   = '3'
            Title    = '说明书 winshell-manual.pdf'
            Hint     = 'XeLaTeX，自动多遍直到交叉引用稳定，自动清理 aux/log'
            Selected = $false
        }
        [pscustomobject]@{
            Key      = 'proof'
            Number   = '4'
            Title    = 'Lean 4 证明'
            Hint     = 'lake build；未安装 Lean 时标记为跳过'
            Selected = $false
        }
    )
}

function Sync-MenuSelection {
    param($Items)

    $shell = $Items | Where-Object Key -eq 'shell'
    $installer = $Items | Where-Object Key -eq 'installer'

    # 安装包必须把两个 exe 编进去，因此没有主程序就没有安装包。
    if ($installer.Selected) { $shell.Selected = $true }

    # build.ps1 的 release 输出固定在 build\，安装器也从这个路径 include_bytes!，
    # 所以 debug/analyze 配置下安装包不可用。
    if ($installer.Selected -and -not (Test-InstallerConfig)) {
        $installer.Selected = $false
        $script:Status = '安装包需要 release/x64，已自动取消；请先切回 release。'
    }
}

function Show-Menu {
    param($Items, [int]$Cursor)

    Clear-Host
    Write-Host ''
    Write-Host '  WinShell Build Center' -ForegroundColor White
    Write-Host '  Windows 上的 GNU/Linux 命令行 —— 选择要构建的组件' -ForegroundColor DarkGray
    Write-Host ''
    Write-Host "  构建配置  $(Get-ConfigLabel)    [C] 切换" -ForegroundColor Yellow
    Write-Host "  输出目录  $script:DistDir" -ForegroundColor DarkGray
    Write-Rule

    for ($i = 0; $i -lt $Items.Count; $i++) {
        $item = $Items[$i]
        $active = ($i -eq $Cursor)
        $mark = if ($item.Selected) { '[x]' } else { '[ ]' }

        if ($item.Key -eq 'installer' -and -not (Test-InstallerConfig)) {
            $mark = '[!]'
            $titleColor = 'DarkGray'
            $hintColor = 'DarkGray'
        } elseif ($active) {
            $titleColor = 'Cyan'
            $hintColor = 'Gray'
        } elseif ($item.Selected) {
            $titleColor = 'Green'
            $hintColor = 'DarkGray'
        } else {
            $titleColor = 'Gray'
            $hintColor = 'DarkGray'
        }

        $prefix = if ($active) { '>' } else { ' ' }
        Write-Host ("  {0} {1} {2}. {3}" -f $prefix, $mark, $item.Number, $item.Title) -ForegroundColor $titleColor
        Write-Host ("        {0}" -f $item.Hint) -ForegroundColor $hintColor
    }

    Write-Rule
    Write-Host '  ↑/↓ 移动    Space / 1-4 勾选    A 全选    N 全不选    C 配置' -ForegroundColor DarkGray
    Write-Host '  Enter 开始构建    Q / Esc 退出' -ForegroundColor DarkGray

    if ($script:Status) {
        Write-Host ''
        Write-Host "  $script:Status" -ForegroundColor Yellow
    }

    Write-Host ''
    $tools = @(
        @{ Name = 'pwsh';    Label = 'pwsh';    Ok = (Get-PwshPath) -ne $null },
        @{ Name = 'gcc';     Label = 'gcc';     Ok = (Test-GccAvailable) },
        @{ Name = 'cargo';   Label = 'cargo';   Ok = (Test-CommandExists 'cargo') },
        @{ Name = 'xelatex'; Label = 'xelatex'; Ok = (Test-CommandExists 'xelatex') },
        @{ Name = 'lake';    Label = 'lake';    Ok = (Test-CommandExists 'lake') }
    )
    Write-Host '  工具链  ' -NoNewline -ForegroundColor DarkGray
    foreach ($tool in $tools) {
        $color = if ($tool.Ok) { 'Green' } else { 'DarkRed' }
        $state = if ($tool.Ok) { 'OK' } else { '缺失' }
        Write-Host ("{0}({1})  " -f $tool.Label, $state) -NoNewline -ForegroundColor $color
    }
    Write-Host ''
    Write-Host ''
}

function Read-MenuAction {
    param($Items)

    $key = [Console]::ReadKey($true)
    switch ([string]$key.Key) {
        'UpArrow' {
            $script:MenuCursor = ($script:MenuCursor - 1 + $Items.Count) % $Items.Count
        }
        'DownArrow' {
            $script:MenuCursor = ($script:MenuCursor + 1) % $Items.Count
        }
        'Spacebar' {
            $Items[$script:MenuCursor].Selected = -not $Items[$script:MenuCursor].Selected
            $script:Status = ''
            Sync-MenuSelection -Items $Items
        }
        'Enter' {
            return 'start'
        }
        'Escape' {
            return 'quit'
        }
        default {
            switch ([string]$key.KeyChar) {
                'q' { return 'quit' }
                'Q' { return 'quit' }
                'a' {
                    foreach ($item in $Items) { $item.Selected = $true }
                    $script:Status = ''
                    Sync-MenuSelection -Items $Items
                }
                'A' {
                    foreach ($item in $Items) { $item.Selected = $true }
                    $script:Status = ''
                    Sync-MenuSelection -Items $Items
                }
                'n' {
                    foreach ($item in $Items) { $item.Selected = $false }
                    $script:Status = ''
                }
                'N' {
                    foreach ($item in $Items) { $item.Selected = $false }
                    $script:Status = ''
                }
                'c' { Switch-Config -Items $Items }
                'C' { Switch-Config -Items $Items }
                '1' { Toggle-Index -Items $Items -Index 0 }
                '2' { Toggle-Index -Items $Items -Index 1 }
                '3' { Toggle-Index -Items $Items -Index 2 }
                '4' { Toggle-Index -Items $Items -Index 3 }
            }
        }
    }
    return 'none'
}

function Toggle-Index {
    param($Items, [int]$Index)
    if ($Index -lt 0 -or $Index -ge $Items.Count) { return }
    $Items[$Index].Selected = -not $Items[$Index].Selected
    $script:Status = ''
    Sync-MenuSelection -Items $Items
}

function Switch-Config {
    param($Items)
    $order = @('release', 'debug', 'analyze')
    $next = ($order.IndexOf($script:Config) + 1) % $order.Count
    $script:Config = $order[$next]
    $script:Status = ''
    Sync-MenuSelection -Items $Items
    if (-not (Test-InstallerConfig)) {
        $script:Status = '安装包仅支持 release/x64；切回 release 后可再次勾选。'
    }
}

function Select-Interactive {
    $items = New-MenuItems
    $script:MenuCursor = 0
    while ($true) {
        Sync-MenuSelection -Items $items
        Show-Menu -Items $items -Cursor $script:MenuCursor
        $action = Read-MenuAction -Items $items
        if ($action -eq 'quit') { return $null }
        if ($action -eq 'start') {
            if (($items | Where-Object Selected).Count -eq 0) {
                $script:Status = '至少选择一项再开始。'
                continue
            }
            return $items
        }
    }
}

# ---------------------------------------------------------------------------
# 构建步骤
# ---------------------------------------------------------------------------

function New-StepResult {
    param(
        [string]$Name,
        [ValidateSet('ok', 'fail', 'skip')]
        [string]$State,
        [string]$Detail = ''
    )
    return [pscustomobject]@{ Name = $Name; State = $State; Detail = $Detail }
}

function Invoke-ShellBuild {
    $pwsh = Get-PwshPath
    if (-not $pwsh) {
        return New-StepResult -Name '主程序' -State 'fail' -Detail '未找到 pwsh 7；build.ps1 需要 PowerShell 7'
    }

    $outDir = Get-ShellOutputDir
    Write-Step "主程序 (Config=$Config)"
    Write-Host "  -> $outDir" -ForegroundColor DarkGray

    $code = Invoke-Native -FilePath $pwsh -Arguments @(
        '-NoProfile', '-File', '.\build.ps1', '-Config', $Config
    ) -WorkingDirectory $script:Root

    if ($code -ne 0) {
        return New-StepResult -Name '主程序' -State 'fail' -Detail "build.ps1 退出码 $code"
    }

    $exe = Join-Path $outDir 'winshell.exe'
    $daemon = Join-Path $outDir 'winshelld.exe'
    if (-not (Test-Path -LiteralPath $exe) -or -not (Test-Path -LiteralPath $daemon)) {
        return New-StepResult -Name '主程序' -State 'fail' -Detail '构建结束但输出文件不存在'
    }

    return New-StepResult -Name '主程序' -State 'ok' -Detail $outDir
}

function Get-InstallerTargetDir {
    <#
      GNU 工具链的 dlltool / ld 处理不了含中文等非 ASCII 字符的路径（源码放在
      这样的目录里时，cargo 在默认 target 下会因为 dlltool 无法创建 .lib 而
      失败）。这里给 cargo 指定一个纯 ASCII 的 target 目录：优先把
      %LOCALAPPDATA%\WinShell\cargo-target 取 8.3 短路径，短路径仍非 ASCII 时
      退回 %TEMP%\winshell-cargo-target。源码目录本身留在任意位置都可以。
    #>
    if (-not ('WinShellAsciiPath' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class WinShellAsciiPath {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint GetShortPathNameW(string longPath, StringBuilder shortPath, uint size);
    public static string Short(string p) {
        var sb = new StringBuilder(1024);
        uint n = GetShortPathNameW(p, sb, (uint)sb.Capacity);
        return n == 0 ? p : sb.ToString(0, (int)n);
    }
    public static bool IsAscii(string p) {
        foreach (char c in p) { if (c > 127) return false; }
        return true;
    }
}
'@
    }
    $candidates = @(
        (Join-Path $env:LOCALAPPDATA 'WinShell\cargo-target'),
        (Join-Path $env:TEMP 'winshell-cargo-target')
    )
    foreach ($candidate in $candidates) {
        try {
            New-Item -ItemType Directory -Force -Path $candidate > $null
            $short = [WinShellAsciiPath]::Short($candidate)
            if ([WinShellAsciiPath]::IsAscii($short)) { return $short }
            if ([WinShellAsciiPath]::IsAscii($candidate)) { return $candidate }
        } catch { }
    }
    return $candidates[0]
}

function Invoke-InstallerBuild {
    if (-not (Test-InstallerConfig)) {
        return New-StepResult -Name '安装包' -State 'fail' -Detail '仅支持 release/x64'
    }
    if (-not (Test-CommandExists 'cargo')) {
        return New-StepResult -Name '安装包' -State 'fail' -Detail '未找到 cargo'
    }

    # 安装器使用 GNU 宿主 Rust 工具链（x86_64-pc-windows-gnu），链接器与资源
    # 编译器来自 MinGW-w64 GCC；把便携 GCC 的 bin 放进 PATH，保证 cargo 能找
    # 到 gcc 与 windres，而不再依赖 MSVC / Windows SDK。
    $gccBin = Join-Path $env:LOCALAPPDATA 'WinShell\toolchains\gcc\mingw64\bin'
    if (Test-Path -LiteralPath (Join-Path $gccBin 'gcc.exe')) {
        $env:Path = "$gccBin;$env:Path"
    }
    if (-not (Test-CommandExists 'gcc') -or -not (Test-CommandExists 'windres')) {
        return New-StepResult -Name '安装包' -State 'fail' -Detail '未找到 GCC 工具链（gcc / windres），请安装 MinGW-w64 GCC'
    }

    $shellDir = Get-ShellOutputDir
    foreach ($name in @('winshell.exe', 'winshelld.exe')) {
        $path = Join-Path $shellDir $name
        if (-not (Test-Path -LiteralPath $path)) {
            return New-StepResult -Name '安装包' -State 'fail' -Detail "缺少 $path；请先构建主程序"
        }
    }

    # rust-toolchain.toml 指定了 GNU 工具链；确认实际生效的是 windows-gnu，
    # 避免机器上只剩 MSVC 宿主工具链时给出难懂的链接错误。
    Push-Location $script:InstallerDir
    try {
        $rustcInfo = (& rustc -vV 2>&1 | Out-String)
    } finally {
        Pop-Location
    }
    if ($rustcInfo -notmatch 'host:\s*x86_64-pc-windows-gnu') {
        return New-StepResult -Name '安装包' -State 'fail' -Detail '需要 GNU Rust 工具链：rustup toolchain install stable-x86_64-pc-windows-gnu --profile minimal'
    }

    $version = Get-InstallerVersion
    $targetDir = Get-InstallerTargetDir
    $sourceExe = Join-Path $targetDir 'release\winshell-installer.exe'
    $distExe = Join-Path $script:DistDir ("winshell-{0}-setup.exe" -f $version)

    Write-Step "安装包 (v$version, GNU Rust)"
    Write-Host "  -> $distExe" -ForegroundColor DarkGray

    $env:CARGO_TARGET_DIR = $targetDir
    $code = Invoke-Native -FilePath 'cargo' -Arguments @('build', '--release', '--locked') -WorkingDirectory $script:InstallerDir

    if ($code -ne 0) {
        return New-StepResult -Name '安装包' -State 'fail' -Detail "cargo build 退出码 $code"
    }
    if (-not (Test-Path -LiteralPath $sourceExe)) {
        return New-StepResult -Name '安装包' -State 'fail' -Detail 'cargo 成功但未找到 winshell-installer.exe'
    }

    New-Item -ItemType Directory -Force -Path $script:DistDir > $null
    Copy-Item -LiteralPath $sourceExe -Destination $distExe -Force
    return New-StepResult -Name '安装包' -State 'ok' -Detail $distExe
}

function Clear-TexAux {
    if (-not (Test-Path -LiteralPath $script:ManualDir)) { return }
    # 连源目录里的 PDF 一起清掉：最终产物只留在 ..\build，避免源码树里出现
    # 第二份可能过期的说明书。
    $patterns = @('*.aux', '*.log', '*.out', '*.toc', '*.lof', '*.lot', '*.xdv', '*.synctex.gz', 'winshell-manual.pdf')
    foreach ($pattern in $patterns) {
        Get-ChildItem -LiteralPath $script:ManualDir -Filter $pattern -File -ErrorAction SilentlyContinue |
            Remove-Item -Force -ErrorAction SilentlyContinue
    }
}

function Invoke-ManualBuild {
    if (-not (Test-CommandExists 'xelatex')) {
        return New-StepResult -Name '说明书' -State 'fail' -Detail '未找到 xelatex'
    }

    $main = Join-Path $script:ManualDir 'winshell-manual.tex'
    $pdf = Join-Path $script:ManualDir 'winshell-manual.pdf'
    if (-not (Test-Path -LiteralPath $main)) {
        return New-StepResult -Name '说明书' -State 'fail' -Detail "缺少 $main"
    }

    $version = Get-InstallerVersion
    $distPdf = Join-Path $script:DistDir ("winshell-manual-{0}.pdf" -f $version)
    $log = Join-Path $script:ManualDir 'winshell-manual.log'

    Write-Step '说明书 (XeLaTeX 自动多遍)'
    Write-Host "  -> $distPdf" -ForegroundColor DarkGray

    # 先清掉上一轮 aux/log，避免旧目录或旧引用影响这一轮。
    Clear-TexAux

    Push-Location $script:ManualDir
    try {
        # 目录与交叉引用可能改变页数（从而再次改变目录页数），两遍不一定稳定；
        # 最多四遍，第二遍起只要日志不再要求重跑就提前结束。
        for ($pass = 1; $pass -le 4; $pass++) {
            Write-Host "  第 $pass 遍..." -ForegroundColor DarkGray
            # 不把 stdout 直接重定向到 xelatex 自己的 .log：那会锁住日志文件，
            # xelatex 会报 "I can't write on file winshell-manual.log"。
            $output = & xelatex -interaction=nonstopmode -halt-on-error winshell-manual.tex 2>&1
            $code = $LASTEXITCODE
            if ($null -ne $output) {
                foreach ($line in $output) { Write-Host $line }
            }
            if ($code -ne 0) {
                Write-Host '  XeLaTeX 失败，日志末尾：' -ForegroundColor Red
                if (Test-Path -LiteralPath $log) {
                    Get-Content -LiteralPath $log -Tail 30 | ForEach-Object { Write-Host $_ }
                }
                return New-StepResult -Name '说明书' -State 'fail' -Detail "xelatex 第 $pass 遍退出码 $code"
            }
            $joined = ($output | Out-String)
            if ($pass -ge 2 -and $joined -notmatch 'Rerun to get|Label\(s\) may have changed') {
                break
            }
        }
    } finally {
        Pop-Location
    }

    if (-not (Test-Path -LiteralPath $pdf)) {
        return New-StepResult -Name '说明书' -State 'fail' -Detail '编译结束但 PDF 不存在'
    }

    New-Item -ItemType Directory -Force -Path $script:DistDir > $null
    Copy-Item -LiteralPath $pdf -Destination $distPdf -Force
    Clear-TexAux
    return New-StepResult -Name '说明书' -State 'ok' -Detail $distPdf
}

function Test-LeanToolchainAvailable {
    <#
      elan 的 lake/lean 只是 shim：工具链没装时，lake build 会先去下载
      lean4-*.tar.zst。离线或公司网络会在这里超时，看起来像“证明编译失败”，
      实际只是本机没有工具链。这里只检查已安装工具链，不触发下载。
    #>
    $elan = Get-Command elan -ErrorAction SilentlyContinue
    if ($elan) {
        $list = & $elan.Source toolchain list 2>$null
        if ($LASTEXITCODE -eq 0) {
            $text = ($list | Out-String)
            if ($text -match 'no installed toolchains') { return $false }
            return $true
        }
    }

    # 没有 elan 命令时，看默认工具链目录；有独立 Lean 安装的情况不拦，
    # 让 lake 自己尝试。
    $toolchainDir = Join-Path $env:USERPROFILE '.elan\toolchains'
    if (Test-Path -LiteralPath $toolchainDir) {
        $toolchains = Get-ChildItem -LiteralPath $toolchainDir -Directory -ErrorAction SilentlyContinue
        if ($toolchains.Count -eq 0) { return $false }
    }
    return $true
}

function Invoke-ProofBuild {
    if (-not (Test-CommandExists 'lake')) {
        return New-StepResult -Name 'Lean 证明' -State 'skip' -Detail '未找到 lake，跳过'
    }
    if (-not (Test-LeanToolchainAvailable)) {
        return New-StepResult -Name 'Lean 证明' -State 'skip' -Detail '本机未安装 Lean 工具链；首次构建需联网下载，已跳过'
    }

    $lakefile = Join-Path $script:ProofDir 'lakefile.toml'
    if (-not (Test-Path -LiteralPath $lakefile)) {
        return New-StepResult -Name 'Lean 证明' -State 'fail' -Detail "缺少 $lakefile"
    }

    Write-Step 'Lean 证明 (lake build)'
    $code = Invoke-Native -FilePath 'lake' -Arguments @('build') -WorkingDirectory $script:ProofDir

    if ($code -ne 0) {
        return New-StepResult -Name 'Lean 证明' -State 'fail' -Detail "lake build 退出码 $code"
    }
    return New-StepResult -Name 'Lean 证明' -State 'ok' -Detail 'lake build 成功'
}

# ---------------------------------------------------------------------------
# 构建调度
# ---------------------------------------------------------------------------

function Invoke-SelectedBuilds {
    param($Items)

    $selected = @{}
    foreach ($item in $Items) {
        if ($item.Selected) { $selected[$item.Key] = $true }
    }

    # 安装包依赖主程序；即使调用方只传了 installer，也补齐 shell。
    if ($selected.ContainsKey('installer')) { $selected['shell'] = $true }

    if ($selected.Count -eq 0) {
        Write-Host '  没有选择任何组件。' -ForegroundColor Yellow
        return @()
    }

    $results = @()
    $shellResult = $null
    if ($selected.ContainsKey('shell')) {
        $shellResult = Invoke-ShellBuild
        $results += $shellResult
    }
    if ($selected.ContainsKey('installer')) {
        if ($null -eq $shellResult) {
            $results += New-StepResult -Name '安装包' -State 'fail' -Detail '安装包依赖主程序，但主程序没有构建'
        } elseif ($shellResult.State -ne 'ok') {
            # 不拿上一轮的旧 exe 去打包：主程序失败时安装包直接失败。
            $results += New-StepResult -Name '安装包' -State 'fail' -Detail '主程序构建失败，已停止打包'
        } else {
            $results += Invoke-InstallerBuild
        }
    }
    if ($selected.ContainsKey('manual')) {
        $results += Invoke-ManualBuild
    }
    if ($selected.ContainsKey('proof')) {
        $results += Invoke-ProofBuild
    }
    return $results
}

function Show-Summary {
    param($Results)

    Write-Host ''
    Write-Rule
    Write-Host '  构建结果' -ForegroundColor Cyan
    Write-Rule

    foreach ($result in $Results) {
        $color = switch ($result.State) {
            'ok'   { 'Green' }
            'skip' { 'Yellow' }
            default { 'Red' }
        }
        $label = switch ($result.State) {
            'ok'   { '成功' }
            'skip' { '跳过' }
            default { '失败' }
        }
        Write-Host ("  [{0}] {1}" -f $label, $result.Name) -ForegroundColor $color
        if ($result.Detail) {
            Write-Host ("        {0}" -f $result.Detail) -ForegroundColor DarkGray
        }
    }

    $failed = @($Results | Where-Object State -eq 'fail')
    Write-Host ''
    if ($failed.Count -eq 0) {
        Write-Host '  全部完成。分发文件在：' -ForegroundColor Green
        Write-Host "  $script:DistDir" -ForegroundColor Green
        if (Test-Path -LiteralPath $script:DistDir) {
            Get-ChildItem -LiteralPath $script:DistDir -File |
                Sort-Object Name |
                ForEach-Object {
                    Write-Host ("    {0}  ({1:N0} B)" -f $_.Name, $_.Length) -ForegroundColor Gray
                }
        }
    } else {
        Write-Host ("  有 {0} 个步骤失败；请查看上面的输出。" -f $failed.Count) -ForegroundColor Red
    }
    Write-Host ''
}

# ---------------------------------------------------------------------------
# 入口
# ---------------------------------------------------------------------------

$items = New-MenuItems

if ($Only) {
    # `pwsh -File .\build-menu.ps1 -Only shell,installer` passes the comma-joined
    # value as one string, while an in-session call passes a real array. Accept
    # both and reject unknown component names explicitly.
    $Only = @($Only | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
    $validKeys = @('shell', 'installer', 'manual', 'proof')
    foreach ($key in $Only) {
        if ($validKeys -notcontains $key) {
            throw "未知组件 '$key'；可取值：$($validKeys -join ', ')。"
        }
    }
}

if ($All -and $Only) {
    throw '不能同时使用 -All 和 -Only。'
}

if ($All) {
    foreach ($item in $items) { $item.Selected = $true }
    Sync-MenuSelection -Items $items
} elseif ($Only) {
    foreach ($item in $items) { $item.Selected = $false }
    foreach ($key in $Only) {
        $target = $items | Where-Object Key -eq $key
        if ($target) { $target.Selected = $true }
    }
    Sync-MenuSelection -Items $items

    # 非交互模式下不能像菜单那样“自动取消”安装包；用户明确点名要它时
    # 应该直接报错，而不是悄悄只做别的事情。
    if (($Only -contains 'installer') -and -not (Test-InstallerConfig)) {
        throw '安装包只支持 release/x64；当前 Config 不是 release。'
    }
} else {
    if ([Console]::IsInputRedirected) {
        throw '当前输入不是交互终端。请使用 -All 或 -Only <组件> 运行。'
    }
    $items = Select-Interactive
    if ($null -eq $items) { return }
}

$script:Results = Invoke-SelectedBuilds -Items $items
Show-Summary -Results $script:Results

$failed = @($script:Results | Where-Object State -eq 'fail')
if (-not $NoPause) {
    Write-Host '  按任意键退出...' -ForegroundColor DarkGray
    try { [void][Console]::ReadKey($true) } catch { }
}

if ($failed.Count -gt 0) { exit 1 }
exit 0
