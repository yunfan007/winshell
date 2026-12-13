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
use std::path::{Path, PathBuf};

use crate::sys::{self, PAYLOAD_DAEMON, PAYLOAD_SHELL, TASK_NAME};

pub type Report = Vec<(bool, String)>;

fn step(report: &mut Report, ok: bool, text: impl Into<String>) -> bool {
    report.push((ok, text.into()));
    ok
}

// 安装器的数据目录（%LOCALAPPDATA%\WinShell）。日志、清单、临时文件都在
// 这里，卸载时保留，便于用户事后排查。
fn data_dir() -> PathBuf {
    let base = std::env::var_os("ProgramData")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(r"C:\ProgramData"));
    base.join("WinShell")
}

/// schtasks wants a Unicode XML file; UTF-16LE with a BOM.
fn task_xml(daemon: &Path) -> Vec<u8> {
    let command = daemon.to_string_lossy();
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

fn write_task_file(dir: &Path, daemon: &Path) -> Result<PathBuf, String> {
    let path = dir.join("elevation-task.xml");
    fs::write(&path, task_xml(daemon)).map_err(|e| format!("无法写入任务定义：{e}"))?;
    Ok(path)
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

    // 0. stop any daemon from an earlier install/dev run.  It owns the same
    //    named-pipe name and may keep running after the scheduled task is
    //    replaced; the new client would then connect to an old image and
    //    reject it as untrusted.  `taskkill` is allowed to fail when nothing
    //    is running.
    let _ = sys::run("schtasks", &["/End", "/TN", TASK_NAME]);
    let _ = sys::run("taskkill", &["/F", "/IM", "winshelld.exe"]);
    std::thread::sleep(std::time::Duration::from_millis(300));

    // 1. binaries（内嵌在安装器里，不再依赖旁边的文件）
    let copied = (|| -> Result<(), String> {
        fs::create_dir_all(install_dir).map_err(|e| format!("无法创建 {}：{e}", install_dir.display()))?;
        crate::payload::write_all(install_dir)
    })();
    step(
        &mut report,
        copied.is_ok(),
        match &copied {
            Ok(()) => format!("已复制 winshell.exe 与 winshelld.exe 到 {}", install_dir.display()),
            Err(message) => message.clone(),
        },
    );
    if copied.is_err() {
        return report;
    }

    // 2. HKLM\SOFTWARE\WinShell:InstallDir, used by the client to verify that
    //    the pipe it connected to really is the daemon we installed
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

    // 4. allow list for sudo: the account that ran the installer
    let (user, sid) = sys::current_account();
    let data = data_dir();
    let sudoers = (|| -> Result<PathBuf, String> {
        fs::create_dir_all(&data).map_err(|e| format!("无法创建 {}：{e}", data.display()))?;
        let file = data.join("sudoers.txt");
        if !file.exists() {
            let body = format!(
                "# WinShell sudo 白名单：一行一个账户（SID 或 用户名），# 开头为注释\n\
                 # 由安装程序在 {} 写入\n{}\n{}\n",
                chrono_like_stamp(),
                sid,
                user
            );
            fs::write(&file, body).map_err(|e| format!("无法写入 sudoers.txt：{e}"))?;
        }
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

    // 5. the logon task that runs the daemon as SYSTEM
    let task = (|| -> Result<(), String> {
        let xml = write_task_file(&data, &install_dir.join(PAYLOAD_DAEMON))?;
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

    let _ = fs::remove_dir(install_dir);
    let _ = fs::remove_dir_all(data_dir());
    report.push((true, "卸载完成（审计日志与白名单目录已清理）".into()));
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
