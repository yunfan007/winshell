<p align="center"><img src="source/assets/winshell.png" width="120" alt="WinShell"></p>

<h1 align="center">WinShell</h1>

<p align="center"><b>把 GNU/Linux 的命令行，搬进 Windows。</b><br>
104 个常用命令 · 真正的管道与重定向 · 可用的 sudo / su · 一个 exe 装完</p>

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

1. 从 [Releases](https://github.com/yunfan007/winshell/releases/latest) 下载 `winshell-1.1.0-setup.exe`，双击安装；
2. 打开一个新终端，输入 `winshell`；
3. 试试这些：

```sh
# 管道、排序、计数，一条命令走完
grep -c "" README.md

# 命令替换 + 算术
echo "files: $(ls -1 | wc -l), sum: $((3 * 7))"

# 真正可用的 sudo：输入当前 Windows 账户的密码
sudo net session

# 中文手册，143 条，按命令查
man sed
```

安装器会把 `winshell.exe` 与提权守护进程 `winshelld.exe` 放进安装目录，并注册一个以 `SYSTEM` 运行的计划任务；只有 `sudo` / `su` 真正需要提权时才会用到它。

## 它能做什么

| 能力 | 说明 |
|---|---|
| **104 个命令** | 覆盖文件与目录、文本处理、进程与系统、校验与编码、终端控制等 10 类；清单见 `help` 或说明书第 6 章 |
| **39 个内建** | `cd` `export` `read` `test` `eval` `source` `jobs` 等，语义按 POSIX，清单用 `help` 查看 |
| **完整语法** | 引号与转义、`${v:-x}` 系列、`$(...)`、`$((...))`、`<<` / `<<-` / `<<<`、`&&` `\|\|`、`if` `for` `while` `case`、函数与 `local`、后台作业 |
| **文本处理** | `grep` / `sed` / `awk` / `sort` / `cut` / `tr` / `find` / `xargs` 常用选项齐全；`awk` 支持字段、模式、`BEGIN`/`END`、数组与 `for (k in a)` |
| **真实管道** | 段间用匿名管道连接，`yes \| head` 不会互锁；重定向支持 `2>&1`、`&>`、`<>` |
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

需要 **PowerShell 7** 与项目离线工具包提供的 **GCC 16.2 / MinGW-w64 14 / UCRT**；源码按 **C23** 编译。安装器仍使用 **Rust stable MSVC**，因此离线包保留 MSVC 与 Windows SDK 作为 Rust 的 Windows linker/SDK。Lean 证明需另行安装 elan 管理器和 `source/proof/lean-toolchain` 指定的版本；当前离线工具包不包含 Lean。编译说明书需要 **XeLaTeX**（ctex）；你已有的 TeX 不会被脚本下载或改动。

构建脚本默认使用 GCC/MinGW-w64 构建主程序和守护进程：

```powershell
pwsh -NoProfile -File .\source\build.ps1
```

发布构建使用 GCC C23 与 LTO、函数/数据段回收、栈保护与栈冲突探测、高熵 ASLR 和通用 x86-64 调优；debug 与 analyze 配置保留独立参数。GCC 会优先从 PATH 查找，找不到时回退到离线工具包的安装目录。MSVC C 后端已移除。

离线工具链分两步制作和安装。先在联网的准备机运行收集脚本：它会先递归盘点整个 F 盘的现有工具链和安装介质，能复用则优先复用；缺少时保存 PowerShell x64 portable ZIP、创建包含 MSVC/Windows SDK 的 Visual Studio 官方离线布局，并将 Rust stable MSVC 编译器及 Cargo 打成 portable 归档。VS 离线布局可能需要数 GB 空间和较长下载时间；脚本只在项目目录生成介质，不安装到准备机：

```powershell
pwsh -NoProfile -File .\source\toolchains\prepare-offline-toolchains.ps1
```

准备好后，将整个 `source\toolchains` 目录复制到目标电脑；安装脚本与 `offline-toolchains` 介质目录位于同一位置。目标电脑可先用系统自带的 Windows PowerShell 检查介质，再以管理员身份执行离线安装（PowerShell ZIP 会安装到当前用户目录，Visual Studio Build Tools 需要管理员权限）。整个目标机安装脚本不访问网络：

```powershell
powershell.exe -NoProfile -File .\source\toolchains\install-toolchains.ps1 -CheckOnly
```

安装并验证本地介质中的 PowerShell、GCC/MinGW-w64、MSVC/SDK 和 Rust 工具链：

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

# 安装器（会内嵌上面两个 exe）-> installer\target\release\winshell-installer.exe
cd installer
cargo build --release

# 说明书 -> tex\manual\winshell-manual.pdf（跑两遍出目录与交叉引用）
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
  src/          入口、core/、applets/（104 个命令）
  include/      公共头文件
  installer/    Rust + egui 安装向导
  assets/       图标、资源脚本
  scripts/      图标生成与基础回归验证
  toolchains/   GCC/MSVC/Rust 离线工具链包及准备/安装脚本
  tex/manual/   说明书的 LaTeX 源码
  build.ps1     主构建脚本
  build-menu.ps1 交互式构建中心
build/          最新安装包与 PDF
```

## 安全模型

- 普通命令永远以当前用户权限运行，**不会**因为“安装器是管理员”就整体提权；
- `sudo` / `su` 通过本机命名管道把命令交给 `SYSTEM` 守护进程，管道有 DACL，只接受同机、同会话、已认证的客户端；
- 密码只在栈上短暂存在，读完立即 `SecureZeroMemory`，不写入环境、日志或命令行；
- 守护进程只允许管理员组或 `sudoers.txt` 中的账户，认证失败 5 次锁定 60 秒，每次请求写审计日志。
- SYSTEM 守护进程只从 Program Files 下的专用目录启动；安装器收紧程序目录与 `%ProgramData%\WinShell` 的 ACL，普通 Users 只有读取/执行权限，管理员与 SYSTEM 保有完全控制。安装目录不在 Program Files 下时会拒绝安装。

## 已知边界

- 进程替换 `<(...)` / `>(...)`、数组、`coproc` 未实现；
- Windows 没有 POSIX 权限位与 ACL 之外的 `chmod` 语义，模式位只落地只读位；
- `fmt` 的断行是代价最优算法，极端宽度下与 GNU 的贪心结果不同；
- 图形安装器的界面路径、真实控制台的方向键与窗口缩放只能人工验证。

这些差异在说明书里逐条写明，不藏在“已知问题”里糊过去。

## 文档

- 《WinShell 技术说明书》：架构、构建、使用、命令覆盖、内存模型、提权、移植、取舍，[PDF 下载](https://github.com/yunfan007/winshell/releases/latest)，LaTeX 源码在 `source/tex/manual/`；
- 内置手册：`man <命令>`，共 143 条，`man --verify` 可自检覆盖是否完整。

## 许可

本项目采用 **Dfrisc 开放内容协议 1.0（DOCA 1.0）**，全文见 [LICENSE.md](LICENSE.md)。

简单说：可以商用、修改、再发布、闭源集成，**不要求署名**，也不要求衍生作品沿用本协议；作者放弃相关索赔，并不对使用后果作任何担保。具体以协议原文为准。

---

<p align="center"><sub>Built with C23/GCC, Win32, Rust and XeLaTeX. No MSYS runtime, no VM.</sub></p>
