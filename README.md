<p align="center"><img src="source/assets/winshell.png" width="120" alt="WinShell"></p>

<h1 align="center">WinShell</h1>

<p align="center"><b>把 GNU/Linux 的命令行，搬进 Windows。</b><br>
111 个命令（含 about / fortune / cowsay / 4 个趣味小游戏） · 真正的管道与重定向 · 可用的 sudo / su · 一个 exe 装完</p>

<p align="center">
<a href="https://github.com/yunfan007/winshell/releases/latest"><img src="https://img.shields.io/github/v/release/yunfan007/winshell?style=flat-square&color=2ea3a3" alt="release"></a>
<img src="https://img.shields.io/badge/platform-Windows%2010%20%7C%2011-0078D4?style=flat-square" alt="platform">
<img src="https://img.shields.io/badge/language-C23%20%2B%20GCC-555?style=flat-square" alt="C23 + GCC">
<img src="https://img.shields.io/badge/installer-Rust%20%2B%20egui-dea584?style=flat-square" alt="Rust">
<a href="LICENSE.md"><img src="https://img.shields.io/badge/license-DOCA%201.0-4c9?style=flat-square" alt="license"></a>
</p>

---

## 为什么会有这个项目

Windows 并不缺终端：cmd 太老，PowerShell 的语法又是另一套。真正让人别扭的是那些**已经形成肌肉记忆的东西**在 Windows 上不能用：

```sh
grep -rn "TODO" src/ | sort | uniq -c | sort -rn | head
find . -name "*.log" -mtime +7 -delete
tar -tzf pkg.tar.gz | head
sed -i 's/foo/bar/g' config.ini
```

Git Bash 能跑，但它带着一整套 MSYS 运行时，路径、信号、权限都是“模拟”的；WSL 很完整，可它是另一台机器，访问 Windows 文件要跨层，启动也不便宜。

WinShell 走第三条路：**原生 Win32 进程，自己实现 shell 的解析与执行**。不用 MSYS，不用虚拟机，一个 exe 启动即用，路径就是 `C:\...`，但命令、管道、重定向、`$()`、heredoc、函数、`local` 都按 POSIX 的规则来。

## 30 秒上手

1. 从 [Releases](https://github.com/yunfan007/winshell/releases/latest) 下载 `winshell-1.3.0-setup.exe`，双击安装（安装器声明了 `requireAdministrator`，会直接弹 UAC 以管理员身份启动）；
2. 打开一个新终端，输入 `winshell`；也可以在 `Win+R` 里输入 `WinShell`，或在 Windows Terminal 的配置文件列表里选择 WinShell；
3. 试试这些：

```sh
# 管道、排序、计数，一条命令走完
grep -c "" README.md

# 命令替换 + 算术
echo "files: $(ls -1 | wc -l), sum: $((3 * 7))"

# 真正可用的 sudo：输入当前 Windows 账户的密码
sudo net session

# 中文手册，160 条，按命令查
man sed

# 来点娱乐：随机短句配 ASCII 小牛；about 查看版本、作者与协议
fortune | cowsay
about

# 四个小游戏：猜数字、石头剪刀布、井字棋、扫雷（都支持 -s 种子复现）
guess 100
rps 石头
tictactoe
minesweeper -r 6 -c 6 -m 5
```

安装器会把 `winshell.exe` 与提权守护进程 `winshelld.exe` 放进 `Program Files` 下的安装目录（默认 `C:\Program Files\WinShell`），自动加入系统 PATH、登记 App Paths（任意管理员的 `Win+R` 输入 `WinShell` 都能启动）、写入 Windows Terminal 配置片段，并注册一个以 `SYSTEM` 运行的计划任务；同时把卸载器复制到 `%ProgramData%\WinShell\winshell-installer.exe` 并登记到 Windows「设置 → 应用 → 已安装的应用」，点“卸载”即可走 UAC 一键卸载。只有 `sudo` / `su` 真正需要提权时才会用到计划任务。

## 它能做什么

| 能力 | 说明 |
|---|---|
| **111 个命令** | 覆盖文件与目录、文本处理、进程与系统、校验与编码、终端控制、关于与娱乐等；清单见 `help` 或说明书第 6 章 |
| **关于、彩蛋与小游戏** | `about` 打印版本、作者、协议、仓库与实时的命令数量；`fortune` 随机打印内置中英文短句（`-i` 指定编号、`-l` 列出全部）；`cowsay` 把文字或标准输入放进对话气泡，按 UTF-8 显示宽度自动折行（`fortune \| cowsay` 一键组合）；`guess`（猜数字）、`rps`（石头剪刀布）、`tictactoe`（井字棋）、`minesweeper`（扫雷）是四个纯内置小游戏，支持 `-s 种子` 复现，不联网、不读写文件 |
| **48 个内建** | `cd` `export` `declare` `readonly` `read` `test` `eval` `source` `jobs` 等，语义按 POSIX，清单用 `help` 查看 |
| **完整语法** | 引号与转义、`${v:-x}` 系列、`$(...)`、`$((...))`、`<<` / `<<-` / `<<<`、`&&` `\|\|`、`if` `for` `while` `case`、函数与 `local`、变量属性（`declare`/`typeset`/`readonly`、`-i` 整数/算术、`-l`/`-u` 大小写、`-t` trace、`-a` 索引数组、`-A` 关联数组、只读、导出与 nameref 引用、`+n/+x/+i/+l/+u/+t` 清除与解除引用属性、`+a/+A` 数组属性清除规则、`declare -f/-F` 函数查看、`export -n` 取消导出、数组基名标量取 `a[0]`）、完整数组语义（`declare/local -a/-A arr=(...)`、显式下标复合赋值 `a=([2]=two [5]=five)` 与自动下标混合、动态下标 / 算术下标、`${!a[@]}` 键枚举、`${a[idx]:=v}` 默认赋值、nameref 数组、关联数组字符串键 `m[k]=v` / `m=([key]=value)` / 键枚举 / 按值查询、空数组基元数据 `declare -a e=()` 与局部数组帧恢复）
| **文本处理** | `grep` / `sed` / `awk` / `sort` / `cut` / `tr` / `find` / `xargs` 常用选项齐全；`awk` 支持字段、模式、`BEGIN`/`END`、数组、`getline`、输出重定向与自定义函数，以及 `-f/-e`、`ARGV/ARGC`、`ENVIRON`、`system()`、`nextfile`、单字符/段落/多字符与正则 `RS`、`RT`、`sprintf()`、`match()`（含第三参数数组、`RSTART`/`RLENGTH`）、`rand()`/`srand()`、`atan2()` 与 `SUBSEP` 多维下标 |
| **真实管道** | 段间用匿名管道连接，`yes \| head` 不会互锁；重定向支持 `2>&1`、`&>`、`<>`；进程替换 `<(...)` / `>(...)` 用每进程命名管道流式传输，不落临时文件 |
| **sudo / su** | 密码交给 Windows 的 `LogonUserW` 校验；`sudo` 令牌 5 分钟，`su` 不过期并进入 root 上下文 |
| **内存安全** | 自研引用计数运行时（ARC）+ 三档检测：记账、毒化隔离区、保护页 |
| **形式化证明** | Lean 4 覆盖通配匹配器与 ARC 的引用计数配对、弱引用提升、外部根判定、标记-清扫精确性，零 `sorry` |
| **中文手册** | `man <命令>` 每条都有用法、说明、选项、与 Linux 的差异 |

> 每个命令支持的是“常用选项”，不是 GNU coreutils 的全部开关；具体以 `man` 页的“与 Linux 的差异”一节为准。这个项目不假装自己是完整替代品。

## 和别的方案比

| | WinShell | Git Bash | WSL |
|---|---|---|---|
| 运行形态 | 原生 Win32 进程 | MSYS2 运行时 | 轻量虚拟机 |
| 启动成本 | 一个 exe | 一个运行时树 | 发行版 + 虚拟化 |
| Windows 路径 | 原生 `C:\`，同时认 `/c/...` | 挂载映射 | `/mnt/c` 跨层 |
| `sudo` | 有，走 Windows 登录校验 | 无 | 有 |
| 内存模型 | ARC + 检测档位 | 依赖 MSYS | Linux 内核 |

## 从源码构建

需要 **PowerShell 7** 与项目离线工具包提供的 **GCC 16.2 / MinGW-w64 14 / UCRT**；源码按 **C23** 编译。安装器统一使用 **GNU 宿主 Rust 工具链（`stable-x86_64-pc-windows-gnu`）**，链接器与资源编译器同样来自 MinGW-w64 GCC（`gcc` / `windres`），**不需要 MSVC、Visual Studio Build Tools 或 Windows SDK**。Lean 证明需另行安装 elan 管理器和 `source/proof/lean-toolchain` 指定的版本；当前离线工具包不包含 Lean。编译说明书需要 **XeLaTeX**（ctex）；你已有的 TeX 不会被脚本下载或改动。

构建脚本默认使用 GCC/MinGW-w64 构建主程序和守护进程：

```powershell
pwsh -NoProfile -File .\source\build.ps1
```

发布构建使用 GCC C23 与 LTO、函数/数据段回收、栈保护与栈冲突探测、高熵 ASLR 和通用 x86-64 调优；debug 与 analyze 配置保留独立参数。GCC 会优先从 PATH 查找，找不到时回退到离线工具包的安装目录。MSVC C 后端已移除。

离线工具链分两步制作和安装。先在联网的准备机运行收集脚本：它复用已有或下载 PowerShell x64 portable ZIP 与 WinLibs GCC 16.2 归档，并把本机已安装的 GNU 宿主 Rust 工具链（`stable-x86_64-pc-windows-gnu`）打成 portable 归档；不打包任何 Visual Studio / MSVC / Windows SDK 内容。脚本只在项目目录生成介质，不安装到准备机：

```powershell
pwsh -NoProfile -File .\source\toolchains\prepare-offline-toolchains.ps1
```

准备好后，将整个 `source\toolchains` 目录复制到目标电脑；安装脚本与 `offline-toolchains` 介质目录位于同一位置。目标电脑可先用系统自带的 Windows PowerShell 检查介质，再执行离线安装（PowerShell、GCC 与 Rust 都装到当前用户目录，不需要管理员权限）。整个目标机安装脚本不访问网络：

```powershell
powershell.exe -NoProfile -File .\source\toolchains\install-toolchains.ps1 -CheckOnly
```

安装并验证本地介质中的 PowerShell、GCC/MinGW-w64 与 Rust GNU 工具链：

```powershell
powershell.exe -NoProfile -File .\source\toolchains\install-toolchains.ps1
```

可用 `-BuildAfterInstall` 在目标电脑上继续编译 C 主程序、守护进程与 Rust 安装器。离线介质缺少任何一个组件或校验值不符时，安装器会停止并指出缺失项。

最省事的是交互式构建中心：方向键移动，空格勾选，回车开跑。

```powershell
cd source
pwsh -NoProfile -File .\build-menu.ps1
```

它可以在一次会话里选择“主程序 / 安装包 / 说明书 / Lean 证明”，也可以按 `A` 全选；`C` 切换 release、debug、analyze。自动化构建则用：

```powershell
cd source
pwsh -NoProfile -File .\build-menu.ps1 -All
pwsh -NoProfile -File .\build-menu.ps1 -Only shell,installer
```

要跑一遍可重复的基础质量检查（构建主程序后验证内置手册与守护进程自检）：

```powershell
pwsh -NoProfile -File .\scripts\verify.ps1
# 已有当前构建产物时可跳过重编；需要验证形式化证明时加 -Proof
pwsh -NoProfile -File .\scripts\verify.ps1 -NoBuild -Proof
```

检查失败会返回非零退出码，适合接入本地脚本或 CI。`-Proof` 会执行 `lake build`，因此需要已安装对应 Lean 工具链。

也可以直接调用底层脚本：

```powershell
cd source

# 主程序与守护进程 -> build\winshell.exe, build\winshelld.exe
pwsh -NoProfile -File .\build.ps1

# 安装器（GCC + GNU 宿主 Rust；会内嵌上面两个 exe）-> ..\build\winshell-1.3.0-setup.exe
pwsh -NoProfile -File .\build-menu.ps1 -Only installer

# 或直接调 cargo（源码路径须为纯 ASCII；中文路径下请用上面的 build-menu.ps1，
# 它会把 CARGO_TARGET_DIR 指到纯 ASCII 目录以避开 GNU dlltool 的编码问题）
cd installer
cargo build --release --locked

# 说明书 -> build\winshell-manual-1.3.0.pdf（build-menu.ps1 会自动多遍直到交叉引用稳定）
# 手动编译时至少要跑两遍；若日志仍提示 Rerun，再补一遍
cd ..\tex\manual
xelatex -interaction=nonstopmode winshell-manual.tex
xelatex -interaction=nonstopmode winshell-manual.tex
```

构建脚本使用 GCC C23 与 `windres` 编译/链接 `assets\*.rc`（图标与版本资源）。**先编 C，再编安装器**：安装器用 `include_bytes!` 把两个 exe 编进自己，顺序反了就会打出旧程序。

## 目录

```
README.md       项目门面
LICENSE.md      DOCA 1.0 许可协议
source/         源码、LaTeX、Lean 证明、构建脚本
  src/          入口、core/、applets/（111 个命令）
  include/      公共头文件
  installer/    Rust + egui 安装向导
  assets/       图标、资源脚本
  scripts/      图标生成与基础回归验证
  toolchains/   GCC + Rust GNU 离线工具链包及准备/安装脚本
  tex/manual/   说明书的 LaTeX 源码
  build.ps1     主构建脚本
  build-menu.ps1 交互式构建中心
build/          最新安装包与 PDF
```

## 安全模型

- 普通命令永远以当前用户权限运行，**不会**因为“安装器是管理员”就整体提权；
- `sudo` / `su` 通过本机命名管道把命令交给 `SYSTEM` 守护进程，管道有 DACL，只接受同机、已认证的客户端；SYSTEM 守护进程位于会话 0，服务所有本地交互会话；
- 密码只在栈上短暂存在，读完立即 `SecureZeroMemory`，不写入环境、日志或命令行；
- 守护进程只允许管理员组或 `sudoers.txt` 中的账户，认证失败 5 次锁定 60 秒，每次请求写审计日志；`sudoers.txt` 支持用户名、`DOMAIN\user`、`user@domain`、账户 SID，以及 `%组名`、`%DOMAIN\组名`、`%S-1-...` 组条目。
- SYSTEM 守护进程只从 Program Files 下的专用目录启动；安装器收紧程序目录与 `%ProgramData%\WinShell` 的 ACL，普通 Users 只有读取/执行权限，管理员与 SYSTEM 保有完全控制（先用 `takeown` 取回所有者再 `icacls /reset`，旧版遗留的空 DACL 文件可原地修复）。安装目录不在 Program Files 下时会拒绝安装。

## 已知边界

- `coproc` 协进程未实现；`awk` 的真正的嵌套数组 `a[i][j]`（经典 `a[i,j]`/`SUBSEP` 多维下标已可用）与 `|`/`&` 协进程也未实现；`awk` 的可空正则 `RS`（如 `a*`）会忽略零长匹配，只按非空匹配切分；
- `declare`/`typeset`/`local` 支持 `-p/-g/-n/-r/-x/-i/-l/-u/-t/-a/-A/-f/-F` 与 `+n/+x/+i/+l/+u/+t` 清除/解除属性以及 `+a/+A` 的 bash 数组属性清除规则，`export -n` 已实现；`declare -a/-A arr=(...)`、空数组 `a=()` 基元数据、关联数组与局部数组帧恢复已实现；暂不支持 `export -f` 函数导出以及 `declare -fx` 这类组合，显式负下标字面量错误的退出状态与 `declare +nt` 在目标不存在时的 trace 细节尚未完全对齐，`declare -p` 数组按分组打印（关联数组键枚举按字典序而非 bash 内部哈希顺序），详见 `man declare` 与说明书第 5、6 章；
- 进程替换路径是命名管道设备路径（`\\.\pipe\winshell-ps-...`）；像 `cmd /c type` 这种先探测文件属性再打开的外部消费者可能消耗单实例管道而报 `All pipe instances are busy.`，shell 自身重定向与 applet 正常；
- Windows 没有 POSIX 权限位与 ACL 之外的 `chmod` 语义，模式位只落地只读位；
- `fmt` 的断行是代价最优算法，极端宽度下与 GNU 的贪心结果不同；
- 图形安装器的界面路径、真实控制台的方向键与窗口缩放只能人工验证；
- `about`、`fortune`、`cowsay` 与 `guess`、`rps`、`tictactoe`、`minesweeper` 是 WinShell 自带的元信息、娱乐命令与小游戏，不属于 GNU coreutils：`about` 不联网，`fortune` 只读内置的 36 条短句（不读外部数据库），`cowsay` 只支持经典小牛气泡（`-n`、`-W 列宽`），不支持经典 `cowsay` 的 `-f` 等角色表情选项与 `COWPATH` 牛文件；四个小游戏只用进程内状态，支持 `-s 种子` 复现，不联网、不读写文件。

这些差异在说明书里逐条写明，不藏在“已知问题”里糊过去。

## 文档

- 《WinShell 技术说明书》：架构、构建、使用、命令覆盖、内存模型、提权、移植、取舍，[PDF 下载](https://github.com/yunfan007/winshell/releases/latest)，LaTeX 源码在 `source/tex/manual/`；
- 内置手册：`man <命令>`，共 160 条，`man --verify` 可自检覆盖是否完整。

## 许可

本项目采用 **Dfrisc 开放内容协议 1.0（DOCA 1.0）**，全文见 [LICENSE.md](LICENSE.md)。

简单说：可以商用、修改、再发布、闭源集成，**不要求署名**，也不要求衍生作品沿用本协议；作者放弃相关索赔，并不对使用后果作任何担保。具体以协议原文为准。

---

<p align="center"><sub>Built with C23/GCC, Win32, Rust and XeLaTeX. No MSYS runtime, no VM.</sub></p>
