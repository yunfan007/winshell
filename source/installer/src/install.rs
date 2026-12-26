// =============================================================================
// install.rs — 安装、卸载与状态检查的实际步骤
//
// 安装顺序（每一步失败都写进 Report，后续步骤按依赖关系决定是否继续）：
//   1. 建目录，写入 winshell.exe / winshelld.exe；
//   2. 写环境变量与 PATH（只追加一次，重复安装不重复加）；
//   3. 注册计划任务 WinShell\ElevationDaemon，让它以 SYSTEM 常驻；
//   4. 启动守护进程并做一次握手自检；
//   5. 写卸载信息与安装清单，供 uninstall 精确回滚。
//
// 约定
//   - 任何一步失败都不静默：Report 里记录“做了什么/为什么失败/如何手工修复”；
//   - 卸载只删自己写下的东西，用户数据目录与 sudoers.txt 保留；
//   - 所有路径都用绝对路径，避免受当前工作目录影响。
// =============================================================================

use std::fs;
use std::os::windows::fs::MetadataExt;
use std::path::{Path, PathBuf};

use crate::sys::{self, PAYLOAD_DAEMON, PAYLOAD_SHELL, PAYLOAD_UNINSTALLER, TASK_NAME};

pub type Report = Vec<(bool, String)>;

fn step(report: &mut Report, ok: bool, text: impl Into<String>) -> bool {
    report.push((ok, text.into()));
    ok
}

// 安装器的数据目录（%ProgramData%\WinShell）。日志、清单、临时文件都在
// 这里，卸载时保留，便于用户事后排查。
fn data_dir() -> Result<PathBuf, String> {
    Ok(sys::program_data_dir()?.join("WinShell"))
}

/// A Windows drive prefix (for example `\\?\C:`) is not itself a directory.
/// Walk real ancestors, not Components, and reject *all* reparse tags.
fn validate_directory_chain(path: &Path) -> Result<(), String> {
    for directory in path.ancestors() {
        let metadata = fs::symlink_metadata(directory)
            .map_err(|e| format!("无法检查安装路径 {}：{e}", directory.display()))?;
        if !metadata.is_dir() || metadata.file_attributes() & 0x400 != 0 {
            return Err(format!("路径必须是普通目录，不能含重解析点：{}", directory.display()));
        }
    }
    Ok(())
}

/// Canonical paths are useful for checking containment, but PATH, registry
/// entries and Task Scheduler must use a conventional drive-qualified path.
fn external_install_path(path: &Path) -> Result<PathBuf, String> {
    let text = path.to_str().ok_or_else(|| "安装路径无法转换为 Unicode".to_string())?;
    let text = text.strip_prefix(r"\\?\").unwrap_or(text);
    let bytes = text.as_bytes();
    if bytes.len() < 3 || !bytes[0].is_ascii_alphabetic() || &bytes[1..3] != b":\\" {
        return Err("SYSTEM 守护进程必须安装到本机磁盘的绝对路径".into());
    }
    Ok(PathBuf::from(text))
}

fn prepare_data_dir() -> Result<PathBuf, String> {
    let requested = data_dir()?;
    let parent = requested
        .parent()
        .ok_or_else(|| "ProgramData 路径缺少父目录".to_string())?;
    let parent = fs::canonicalize(parent)
        .map_err(|e| format!("无法解析 ProgramData {}：{e}", parent.display()))?;
    fs::create_dir_all(&requested)
        .map_err(|e| format!("无法创建 {}：{e}", requested.display()))?;
    let metadata = fs::symlink_metadata(&requested)
        .map_err(|e| format!("无法检查数据目录 {}：{e}", requested.display()))?;
    if metadata.file_type().is_symlink() {
        return Err(format!("数据目录不能是重解析点：{}", requested.display()));
    }
    let canonical = fs::canonicalize(&requested)
        .map_err(|e| format!("无法解析数据目录 {}：{e}", requested.display()))?;
    if canonical.parent() != Some(parent.as_path()) {
        return Err(format!("数据目录解析到了预期位置之外：{}", canonical.display()));
    }
    validate_directory_chain(&canonical)?;
    let external = external_install_path(&canonical)?;
    sys::secure_system_tree(&external)?;
    Ok(external)
}

/// Windows Terminal 在 Win11 上读取 %ProgramData%\Microsoft\Windows Terminal\
/// Fragments\<应用名>\*.json，并为其中每个 profile 在标签页下拉列表里生成
/// 一个入口。只写我们自己的子目录，卸载时也只删除这个目录。
fn terminal_fragment_dir() -> Result<PathBuf, String> {
    Ok(sys::program_data_dir()?
        .join("Microsoft")
        .join("Windows Terminal")
        .join("Fragments")
        .join("WinShell"))
}

fn terminal_fragment_json(shell: &Path) -> String {
    let escaped = shell
        .to_string_lossy()
        .replace('\\', "\\\\")
        .replace('"', "\\\"");
    format!(
        r#"{{
  "$schema": "https://aka.ms/terminal-profiles-schema",
  "profiles": [
    {{
      "name": "WinShell",
      "commandline": "\"{escaped}\"",
      "icon": "{escaped}",
      "startingDirectory": "%USERPROFILE%",
      "tabTitle": "WinShell",
      "hidden": false
    }}
  ]
}}
"#
    )
}

fn install_terminal_fragment(shell: &Path) -> Result<PathBuf, String> {
    let dir = terminal_fragment_dir()?;
    fs::create_dir_all(&dir)
        .map_err(|e| format!("无法创建 Windows Terminal 配置目录 {}：{e}", dir.display()))?;
    let file = dir.join("winshell.json");
    fs::write(&file, terminal_fragment_json(shell))
        .map_err(|e| format!("无法写入 Windows Terminal 配置 {}：{e}", file.display()))?;
    Ok(file)
}

fn remove_terminal_fragment() -> Result<(), String> {
    let dir = terminal_fragment_dir()?;
    let file = dir.join("winshell.json");
    match fs::remove_file(&file) {
        Ok(()) => {}
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
        Err(error) => return Err(format!("无法删除 Windows Terminal 配置 {}：{error}", file.display())),
    }
    match fs::remove_dir(&dir) {
        Ok(()) => Ok(()),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(()),
        Err(error) if error.kind() == std::io::ErrorKind::DirectoryNotEmpty => Ok(()),
        Err(error) => Err(format!("无法删除 Windows Terminal 配置目录 {}：{error}", dir.display())),
    }
}

/// 结束任何正在运行的守护进程（旧版安装、开发目录里手动启动的实例）。
/// 同名管道被旧实例占着时，新装的 winshell 会拒绝连接并提示“被非受信任的
/// 程序占用”，所以安装与卸载前都要清掉旧实例。没有进程时 taskkill 会报错，
/// 这里按“本来就没有”处理。
fn stop_running_daemons() {
    let _ = sys::run("taskkill", &["/F", "/IM", PAYLOAD_DAEMON]);
}

/// schtasks wants a Unicode XML file; UTF-16LE with a BOM.
fn task_xml(daemon: &Path) -> Vec<u8> {
    // Install paths can contain XML metacharacters (for example, "R&D").
    // Escape them before embedding the path as XML text.
    let command = xml_escape(&daemon.to_string_lossy());
    let xml = format!(
        r#"<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Author>WinShell</Author>
    <Description>WinShell 提权守护进程：登录时为 sudo 提供 SYSTEM 权限</Description>
  </RegistrationInfo>
  <Triggers>
    <LogonTrigger>
      <Enabled>true</Enabled>
      <Delay>PT15S</Delay>
    </LogonTrigger>
  </Triggers>
  <Principals>
    <Principal id="Author">
      <UserId>S-1-5-18</UserId>
      <RunLevel>HighestAvailable</RunLevel>
    </Principal>
  </Principals>
  <Settings>
    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <AllowHardTerminate>true</AllowHardTerminate>
    <StartWhenAvailable>true</StartWhenAvailable>
    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>
    <AllowStartOnDemand>true</AllowStartOnDemand>
    <Enabled>true</Enabled>
    <Hidden>false</Hidden>
    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>
    <Priority>4</Priority>
  </Settings>
  <Actions Context="Author">
    <Exec>
      <Command>{command}</Command>
      <Arguments>--pipe winshell-elevate-v1</Arguments>
    </Exec>
  </Actions>
</Task>
"#
    );
    let mut bytes = vec![0xFF, 0xFE];
    for unit in xml.encode_utf16() {
        bytes.extend_from_slice(&unit.to_le_bytes());
    }
    bytes
}

fn xml_escape(text: &str) -> String {
    text.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
}

fn write_task_file(dir: &Path, daemon: &Path) -> Result<PathBuf, String> {
    let path = dir.join("elevation-task.xml");
    fs::write(&path, task_xml(daemon)).map_err(|e| format!("无法写入任务定义：{e}"))?;
    Ok(path)
}

/// The SYSTEM daemon must never be launched from a user-writable location.
/// Require the canonical target to remain below Program Files and reject
/// reparse-point components before tightening its ACL.
fn prepare_install_dir(install_dir: &Path) -> Result<PathBuf, String> {
    let program_files = sys::program_files_dir()?;
    let program_files = fs::canonicalize(&program_files)
        .map_err(|e| format!("无法解析 Program Files 目录：{e}"))?;
    let requested = if install_dir.is_absolute() {
        install_dir.to_path_buf()
    } else {
        std::env::current_dir()
            .map_err(|e| format!("无法读取当前目录：{e}"))?
            .join(install_dir)
    };
    let requested_parent = requested
        .parent()
        .ok_or_else(|| "安装目录缺少父目录".to_string())?;
    let canonical_parent = fs::canonicalize(requested_parent)
        .map_err(|e| format!("无法解析安装目录的父目录 {}：{e}", requested_parent.display()))?;
    if canonical_parent != program_files {
        return Err(format!(
            "SYSTEM 守护进程必须直接安装在 Program Files 的专用子目录中：{}",
            requested.display()
        ));
    }
    fs::create_dir_all(&requested)
        .map_err(|e| format!("无法创建 {}：{e}", requested.display()))?;
    let requested_meta = fs::symlink_metadata(&requested)
        .map_err(|e| format!("无法检查安装目录 {}：{e}", requested.display()))?;
    if requested_meta.file_type().is_symlink() {
        return Err(format!("安装目录不能是重解析点：{}", requested.display()));
    }
    let canonical = fs::canonicalize(&requested)
        .map_err(|e| format!("无法解析安装目录 {}：{e}", requested.display()))?;
    if !canonical.starts_with(&program_files) {
        return Err(format!(
            "安装目录解析后越出了 Program Files：{}",
            canonical.display()
        ));
    }
    validate_directory_chain(&canonical)?;
    let external = external_install_path(&canonical)?;
    sys::secure_system_tree(&external)?;
    Ok(external)
}

// 执行完整安装，返回逐步报告。已安装时按“修复安装”处理：覆盖二进制、
// 重写任务与服务配置，但不重复追加 PATH，也不覆盖用户的 sudoers.txt。
pub fn install(install_dir: &Path) -> Report {
    let mut report = Report::new();

    if !step(
        &mut report,
        sys::is_elevated(),
        "管理员权限检查",
    ) {
        report.push((false, "安装需要管理员权限，请用“以管理员身份重新启动”".into()));
        return report;
    }

    // Remove the old task before touching its executable. If ACL preparation or
    // payload writing fails, a previous SYSTEM task must not start an unsafe
    // or partially updated daemon at the next logon.
    if sys::run("schtasks", &["/Query", "/TN", TASK_NAME]).is_ok() {
        let _ = sys::run("schtasks", &["/End", "/TN", TASK_NAME]);
        if let Err(error) = sys::run("schtasks", &["/Delete", "/TN", TASK_NAME, "/F"]) {
            report.push((false, format!("无法停用旧的 SYSTEM 计划任务：{error}")));
            return report;
        }
    }
    stop_running_daemons();
    std::thread::sleep(std::time::Duration::from_millis(300));

    // 1. binaries（内嵌在安装器里，不再依赖旁边的文件）
    let copied = (|| -> Result<PathBuf, String> {
        let secure_dir = prepare_install_dir(install_dir)?;
        crate::payload::write_all(&secure_dir)?;
        // New files are owned by the elevated installer by default. Reapply
        // owner and DACL rules after writing the payload, before task creation.
        sys::secure_system_tree(&secure_dir)?;
        Ok(secure_dir)
    })();
    step(
        &mut report,
        copied.is_ok(),
        match &copied {
            Ok(dir) => format!("已复制 winshell.exe 与 winshelld.exe 到 {}", dir.display()),
            Err(message) => message.clone(),
        },
    );
    if copied.is_err() {
        return report;
    }

    // 2. HKLM\SOFTWARE\WinShell:InstallDir, used by the client to verify that
    //    the pipe it connected to really is the daemon we installed
    let install_dir = copied.as_ref().expect("successful copy has a secure directory");
    let dir_text = install_dir.to_string_lossy().to_string();
    let keyed = sys::set_install_dir(&dir_text);
    step(
        &mut report,
        keyed.is_ok(),
        keyed
            .as_ref()
            .map(|_| format!("已登记 HKLM\\SOFTWARE\\WinShell:InstallDir = {dir_text}"))
            .unwrap_or_else(|e| e.clone()),
    );

    // 3. machine PATH
    let pathed = sys::path_add(&dir_text);
    step(
        &mut report,
        pathed.is_ok(),
        match &pathed {
            Ok(()) => {
                sys::broadcast_environment_change();
                format!("已把 {dir_text} 加入系统 PATH（新开的终端立即生效）")
            }
            Err(e) => e.clone(),
        },
    );

    // 3b. App Paths：让 Win+R 输入 WinShell 在没有刷新环境变量的会话里也能
    //     直接解析到 winshell.exe，并让开始菜单搜索找到它。
    let shell_exe = install_dir.join(PAYLOAD_SHELL);
    let shell_text = shell_exe.to_string_lossy().to_string();
    let app_path = sys::set_app_path(&shell_text, &dir_text);
    step(
        &mut report,
        app_path.is_ok(),
        match &app_path {
            Ok(()) => format!("已登记 App Paths：运行框输入 WinShell 即可启动（{}）", shell_text),
            Err(e) => e.clone(),
        },
    );

    // 4. allow list for sudo: the account that ran the installer
    let (user, sid) = sys::current_account();
    let data = match prepare_data_dir() {
        Ok(path) => path,
        Err(error) => {
            report.push((false, error));
            return report;
        }
    };
    let sudoers = (|| -> Result<PathBuf, String> {
        let file = data.join("sudoers.txt");
        if !file.exists() {
            let body = format!(
                "# WinShell sudo 白名单：一行一个条目（账户名、账户 SID，或 %组名、%组SID），# 开头为注释\n\
                 # 由安装程序在 {} 写入\n{}\n{}\n",
                chrono_like_stamp(),
                sid,
                user
            );
            fs::write(&file, body).map_err(|e| format!("无法写入 sudoers.txt：{e}"))?;
        }
        sys::secure_system_tree(&data)?;
        Ok(file)
    })();
    step(
        &mut report,
        sudoers.is_ok(),
        match &sudoers {
            Ok(file) => format!("sudo 白名单：{}（{} / {}）", file.display(), user, sid),
            Err(e) => e.clone(),
        },
    );
    if sudoers.is_err() {
        report.push((
            false,
            "白名单目录权限未能安全加固，已停止安装且不会注册 SYSTEM 任务".into(),
        ));
        return report;
    }

    // 4a. Windows 应用列表（设置 → 应用 → 已安装的应用 / 控制面板程序和功能）：
    //     卸载器复制到 ProgramData\WinShell，用户从应用列表点“卸载”即可运行
    //     `winshell-installer.exe --uninstall`，不依赖原下载目录里的安装包。
    let listed = (|| -> Result<PathBuf, String> {
        crate::payload::write_uninstaller(&data)?;
        sys::secure_system_tree(&data)?;
        let uninstaller = data.join(PAYLOAD_UNINSTALLER);
        let uninstaller_text = uninstaller.to_string_lossy().into_owned();
        let total_bytes: u64 = [shell_exe.clone(), install_dir.join(PAYLOAD_DAEMON), uninstaller.clone()]
            .iter()
            .filter_map(|path| fs::metadata(path).ok())
            .map(|meta| meta.len())
            .sum();
        let estimated_kb = ((total_bytes + 1023) / 1024).min(u32::MAX as u64) as u32;
        let (year, month, day, _, _, _) = local_parts(0);
        let install_date = format!("{year:04}{month:02}{day:02}");
        sys::set_uninstall_entry(
            &dir_text,
            &shell_text,
            &uninstaller_text,
            estimated_kb,
            &install_date,
        )?;
        Ok(uninstaller)
    })();
    step(
        &mut report,
        listed.is_ok(),
        match &listed {
            Ok(uninstaller) => format!(
                "已注册到 Windows 应用列表：设置 → 应用可一键卸载（{}）",
                uninstaller.display()
            ),
            Err(e) => e.clone(),
        },
    );

    // 4b. Windows Terminal（Win11）的 profile 片段：标签页下拉列表里多出
    //     “WinShell”，点开就是一个跑 winshell.exe 的终端标签。
    let terminal = install_terminal_fragment(&shell_exe);
    step(
        &mut report,
        terminal.is_ok(),
        match &terminal {
            Ok(file) => format!(
                "已注册 Windows Terminal 配置：{}（新开终端后出现在配置文件列表）",
                file.display()
            ),
            Err(e) => e.clone(),
        },
    );

    // 5. the logon task that runs the daemon as SYSTEM
    let task = (|| -> Result<(), String> {
        let xml = write_task_file(&data, &install_dir.join(PAYLOAD_DAEMON))?;
        // The XML file itself was created by the elevated account; reset its
        // owner and DACL before Task Scheduler reads a SYSTEM command from it.
        sys::secure_system_tree(&data)?;
        sys::run(
            "schtasks",
            &[
                "/Create",
                "/TN",
                TASK_NAME,
                "/XML",
                &xml.to_string_lossy(),
                "/F",
            ],
        )?;
        let _ = fs::remove_file(&xml);
        sys::run("schtasks", &["/Run", "/TN", TASK_NAME])?;
        Ok(())
    })();
    step(
        &mut report,
        task.is_ok(),
        match &task {
            Ok(()) => format!("已注册计划任务 {TASK_NAME}（登录时以 SYSTEM 启动）并立即启动"),
            Err(e) => e.clone(),
        },
    );

    // 6. verify the pipe answers
    let mut reachable = false;
    for _ in 0..20 {
        if sys::local_ipc_reachable() {
            reachable = true;
            break;
        }
        std::thread::sleep(std::time::Duration::from_millis(150));
    }
    step(
        &mut report,
        reachable,
        if reachable {
            "守护进程已就绪：管道 \\\\.\\pipe\\winshell-elevate-v1 可连接".to_string()
        } else {
            "守护进程尚未响应；可用 schtasks /Run /TN WinShell\\ElevationDaemon 手动启动".to_string()
        },
    );

    report
}

// 卸载：先停守护进程、删计划任务，再删程序文件与 PATH 项，最后删安装清单。
// 用户数据（日志、sudoers.txt）保留；任何一步失败都记录，并继续做后面的
// 清理——半途而废比“部分清理 + 明确报告”更糟。
pub fn uninstall(install_dir: &Path) -> Report {
    let mut report = Report::new();
    if !step(&mut report, sys::is_elevated(), "管理员权限检查") {
        report.push((false, "卸载需要管理员权限".into()));
        return report;
    }

    let _ = sys::run("schtasks", &["/End", "/TN", TASK_NAME]);
    let deleted_task = sys::run("schtasks", &["/Delete", "/TN", TASK_NAME, "/F"]);
    step(
        &mut report,
        deleted_task.is_ok(),
        match &deleted_task {
            Ok(_) => format!("已删除计划任务 {TASK_NAME}"),
            Err(e) => format!("计划任务删除失败（可能本就没有安装）：{e}"),
        },
    );
    stop_running_daemons();
    std::thread::sleep(std::time::Duration::from_millis(200));

    let dir_text = install_dir.to_string_lossy().to_string();
    let removed_path = sys::path_remove(&dir_text);
    step(
        &mut report,
        removed_path.is_ok(),
        match &removed_path {
            Ok(()) => {
                sys::broadcast_environment_change();
                format!("已从系统 PATH 移除 {dir_text}")
            }
            Err(e) => e.clone(),
        },
    );

    let removed_app_path = sys::remove_app_path();
    step(
        &mut report,
        removed_app_path.is_ok(),
        match &removed_app_path {
            Ok(()) => "已删除 App Paths 注册表项".to_string(),
            Err(e) => e.clone(),
        },
    );

    let removed_listing = sys::remove_uninstall_entry();
    step(
        &mut report,
        removed_listing.is_ok(),
        match &removed_listing {
            Ok(()) => "已从 Windows 应用列表移除 WinShell".to_string(),
            Err(e) => e.clone(),
        },
    );

    let removed_terminal = remove_terminal_fragment();
    step(
        &mut report,
        removed_terminal.is_ok(),
        match &removed_terminal {
            Ok(()) => "已移除 Windows Terminal 的 WinShell 配置".to_string(),
            Err(e) => e.clone(),
        },
    );

    let removed_key = sys::delete_app_key();
    step(
        &mut report,
        removed_key.is_ok(),
        match &removed_key {
            Ok(()) => "已删除注册表项 HKLM\\SOFTWARE\\WinShell".to_string(),
            Err(e) => e.clone(),
        },
    );

    let mut failed: Vec<String> = Vec::new();
    for name in [PAYLOAD_SHELL, PAYLOAD_DAEMON] {
        let file = install_dir.join(name);
        if file.exists() {
            if let Err(e) = fs::remove_file(&file) {
                failed.push(format!("{}：{e}", file.display()));
            }
        }
    }
    step(
        &mut report,
        failed.is_empty(),
        if failed.is_empty() {
            format!("已删除 {} 下的程序文件", install_dir.display())
        } else {
            format!("部分文件被占用，未删除：{}", failed.join("；"))
        },
    );

    // Only remove the installation directory when empty; never delete files
    // that were not installed by WinShell. Keep ProgramData\WinShell because
    // it contains the user's sudoers configuration and diagnostic logs.
    let install_dir_result = match fs::remove_dir(install_dir) {
        Ok(()) => Ok(()),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(()),
        Err(error) if error.kind() == std::io::ErrorKind::DirectoryNotEmpty => Err(format!(
            "安装目录仍含有其他文件，已保留：{}（{error}）",
            install_dir.display()
        )),
        Err(error) => Err(format!("无法移除安装目录 {}：{error}", install_dir.display())),
    };
    step(
        &mut report,
        install_dir_result.is_ok(),
        install_dir_result
            .as_ref()
            .map(|_| format!("已清理安装目录 {}（如有其他文件则保留）", install_dir.display()))
            .unwrap_or_else(|error| error.clone()),
    );

    let ok = report.iter().all(|(step_ok, _)| *step_ok);
    report.push((
        ok,
        if ok {
            format!(
                "卸载完成；用户数据与 sudo 白名单保留在 {}",
                data_dir().map(|path| path.display().to_string()).unwrap_or_else(|_| "ProgramData".into())
            )
        } else {
            format!(
                "卸载未完全完成；用户数据与 sudo 白名单仍保留在 {}",
                data_dir().map(|path| path.display().to_string()).unwrap_or_else(|_| "ProgramData".into())
            )
        },
    ));
    report
}

// 检查当前安装状态：文件是否齐全、任务是否存在、守护进程能否握手、
// PATH 是否包含安装目录。只读，不修改系统。
pub fn status(install_dir: &Path) -> Report {
    let mut report = Report::new();
    let dir_text = install_dir.to_string_lossy().to_string();
    let shell = install_dir.join(PAYLOAD_SHELL);
    let daemon = install_dir.join(PAYLOAD_DAEMON);
    step(&mut report, shell.is_file(), format!("winshell.exe：{}", yes_no(shell.is_file())));
    step(&mut report, daemon.is_file(), format!("winshelld.exe：{}", yes_no(daemon.is_file())));
    let registered = sys::registered_install_dir();
    step(
        &mut report,
        registered.as_deref() == Some(dir_text.as_str()),
        match &registered {
            Some(value) => format!("注册表 InstallDir = {value}"),
            None => "注册表 InstallDir 未设置".to_string(),
        },
    );
    let on_path = sys::path_contains(&dir_text);
    step(&mut report, on_path, format!("系统 PATH 已包含该目录：{}", yes_no(on_path)));
    let shell_text = shell.to_string_lossy().to_string();
    let app_path_ok = sys::app_path()
        .map(|value| value.eq_ignore_ascii_case(&shell_text))
        .unwrap_or(false);
    step(
        &mut report,
        app_path_ok,
        match sys::app_path() {
            Some(value) => format!("App Paths 指向 {value}"),
            None => "App Paths 未登记（Win+R 输入 WinShell 可能找不到）".to_string(),
        },
    );
    let terminal_ok = terminal_fragment_dir()
        .map(|dir| dir.join("winshell.json").is_file())
        .unwrap_or(false);
    step(
        &mut report,
        terminal_ok,
        format!("Windows Terminal 配置（WinShell）：{}", yes_no(terminal_ok)),
    );
    let uninstaller = data_dir().ok().map(|dir| dir.join(PAYLOAD_UNINSTALLER));
    let expected_uninstall = uninstaller
        .as_ref()
        .map(|path| format!("\"{}\" --uninstall", path.to_string_lossy()));
    let registered_uninstall = sys::uninstall_string();
    let listed_ok = uninstaller.as_ref().is_some_and(|path| path.is_file())
        && registered_uninstall.is_some()
        && registered_uninstall == expected_uninstall;
    step(
        &mut report,
        listed_ok,
        match &registered_uninstall {
            Some(value) => format!("Windows 应用列表卸载项：{value}"),
            None => "Windows 应用列表卸载项未登记".to_string(),
        },
    );
    let task = sys::run("schtasks", &["/Query", "/TN", TASK_NAME]);
    step(
        &mut report,
        task.is_ok(),
        match &task {
            Ok(_) => format!("计划任务 {TASK_NAME}：已注册"),
            Err(_) => format!("计划任务 {TASK_NAME}：不存在"),
        },
    );
    let live = sys::local_ipc_reachable();
    step(&mut report, live, format!("守护进程管道可连接：{}", yes_no(live)));
    let (user, sid) = sys::current_account();
    report.push((true, format!("当前账户：{user}（{sid}）")));
    report
}

fn yes_no(value: bool) -> &'static str {
    if value {
        "是"
    } else {
        "否"
    }
}

/// `%Y-%m-%d %H:%M:%S` from the local clock, without pulling in a date crate.
fn chrono_like_stamp() -> String {
    use std::time::{SystemTime, UNIX_EPOCH};
    let secs = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0);
    // local time from the Win32 call keeps this independent of the time zone
    let (year, month, day, hour, minute, second) = local_parts(secs);
    format!("{year:04}-{month:02}-{day:02} {hour:02}:{minute:02}:{second:02}")
}

fn local_parts(_unix: i64) -> (i32, i32, i32, i32, i32, i32) {
    use windows_sys::Win32::Foundation::SYSTEMTIME;
    #[link(name = "kernel32")]
    extern "system" {
        fn GetLocalTime(time: *mut SYSTEMTIME);
    }
    let mut st = SYSTEMTIME::default();
    unsafe { GetLocalTime(&mut st) };
    (
        st.wYear as i32,
        st.wMonth as i32,
        st.wDay as i32,
        st.wHour as i32,
        st.wMinute as i32,
        st.wSecond as i32,
    )
}

#[cfg(test)]
mod tests {
    use super::{external_install_path, task_xml, validate_directory_chain, xml_escape};
    use std::path::Path;

    #[test]
    fn xml_escape_protects_task_path_text() {
        assert_eq!(xml_escape("A&B<C>D"), "A&amp;B&lt;C&gt;D");
    }

    #[test]
    fn regression_canonical_prefix_is_not_a_directory() {
        let root = std::fs::canonicalize(crate::sys::program_files_dir().unwrap()).unwrap();
        let first = root.components().next().unwrap();
        eprintln!("canonical={root:?}; first component={first:?}");
        // Documents why probing every Component of canonicalize() fails before
        // installation: its first component is a bare drive prefix, not C:\\.
        assert!(std::fs::symlink_metadata(std::path::Path::new(first.as_os_str())).is_err());
        assert!(std::fs::symlink_metadata(&root).unwrap().is_dir());
        validate_directory_chain(&root).expect("canonical Program Files must pass directory validation");
        let external = external_install_path(&root).unwrap();
        assert!(!external.to_string_lossy().starts_with(r"\\?\"));
        assert_eq!(std::fs::canonicalize(external).unwrap(), root);
    }

    #[test]
    fn external_paths_reject_unc_and_relative_locations() {
        assert!(external_install_path(Path::new(r"relative\WinShell")).is_err());
        assert!(external_install_path(Path::new(r"\\server\share\WinShell")).is_err());
        assert!(external_install_path(Path::new(r"\\?\UNC\server\share\WinShell")).is_err());
        assert_eq!(
            external_install_path(Path::new(r"\\?\C:\Program Files\WinShell")).unwrap(),
            Path::new(r"C:\Program Files\WinShell")
        );
    }

    #[test]
    fn payload_can_be_extracted_and_run_in_unicode_directory() {
        let root = std::env::temp_dir().join(format!(
            "winshell-install-中文 & space-{}-{}",
            std::process::id(),
            std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap().as_nanos()
        ));
        std::fs::create_dir(&root).unwrap();
        struct Cleanup(std::path::PathBuf);
        impl Drop for Cleanup {
            fn drop(&mut self) { let _ = std::fs::remove_dir_all(&self.0); }
        }
        let _cleanup = Cleanup(root.clone());
        let canonical = std::fs::canonicalize(&root).unwrap();
        validate_directory_chain(&canonical).unwrap();
        let external = external_install_path(&canonical).unwrap();
        crate::payload::write_all(&external).unwrap();
        for (name, args, expected) in [
            ("winshell.exe", vec!["-c", "echo installed-payload"], "installed-payload"),
            ("winshelld.exe", vec!["--selftest"], "winshelld selftest: 5/5"),
        ] {
            let output = std::process::Command::new(external.join(name))
                .args(args).output().unwrap();
            assert!(output.status.success(), "{name} failed: {}", String::from_utf8_lossy(&output.stderr));
            assert!(String::from_utf8_lossy(&output.stdout).contains(expected));
        }
    }

    #[test]
    fn task_xml_is_utf16le_and_escapes_daemon_path() {
        let path = Path::new(r"C:\Program Files\R&D\WinShell\winshelld.exe");
        let bytes = task_xml(path);
        assert_eq!(&bytes[..2], &[0xFF, 0xFE]);
        let units: Vec<u16> = bytes[2..]
            .chunks_exact(2)
            .map(|unit| u16::from_le_bytes([unit[0], unit[1]]))
            .collect();
        let xml = String::from_utf16(&units).expect("task XML should be valid UTF-16");
        assert!(xml.contains(
            r"<Command>C:\Program Files\R&amp;D\WinShell\winshelld.exe</Command>"
        ));
        assert!(xml.contains("<Arguments>--pipe winshell-elevate-v1</Arguments>"));
    }
}
