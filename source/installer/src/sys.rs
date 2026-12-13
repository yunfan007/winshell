// =============================================================================
// sys.rs — Win32 调用的薄封装
//
// 只做四类事：宽字符转换、以隐藏窗口运行子进程并收集输出、判断/请求管理员
// 权限、广播环境变量变更。所有函数都把 Win32 错误码翻成中文错误串，
// 上层不需要自己 FormatMessage。
//
// 注意：relaunch_elevated 会启动一个新的自身进程并退出当前进程，
// 调用后不应再假定后续代码会执行。
// =============================================================================

use std::os::windows::process::CommandExt;
use std::process::Command;

use windows_sys::Win32::Foundation::{HWND, LPARAM, WPARAM};
use windows_sys::Win32::System::Console::{AttachConsole, ATTACH_PARENT_PROCESS};
use windows_sys::Win32::UI::Shell::{IsUserAnAdmin, ShellExecuteW};
use windows_sys::Win32::UI::WindowsAndMessaging::{SendMessageTimeoutW, HWND_BROADCAST};

const CREATE_NO_WINDOW: u32 = 0x0800;
const SW_SHOWNORMAL: i32 = 1;
const WM_SETTINGCHANGE: u32 = 0x001A;
const SMTO_ABORTIFHUNG: u32 = 0x0002;

/// Command line of the elevation daemon as referenced by the scheduled task.
pub const TASK_NAME: &str = "WinShell\\ElevationDaemon";
pub const PIPE_NAME: &str = r"\\.\pipe\winshell-elevate-v1";
pub const PAYLOAD_SHELL: &str = "winshell.exe";
pub const PAYLOAD_DAEMON: &str = "winshelld.exe";

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

/// Runs a program and returns stdout+stderr. `Err` carries the exit code and
/// whatever the tool printed, so the GUI can show the real reason.
pub fn run(program: &str, args: &[&str]) -> Result<String, String> {
    let mut command = Command::new(program);
    command.args(args).creation_flags(CREATE_NO_WINDOW);
    let output = command
        .output()
        .map_err(|e| format!("无法启动 {}：{e}", program))?;
    let mut text = String::from_utf8_lossy(&output.stdout).into_owned();
    let stderr = String::from_utf8_lossy(&output.stderr);
    if !stderr.trim().is_empty() {
        if !text.is_empty() && !text.ends_with('\n') {
            text.push('\n');
        }
        text.push_str(&stderr);
    }
    if output.status.success() {
        Ok(text.trim_end().to_string())
    } else {
        Err(format!(
            "{} 失败（退出码 {:?}）：{}",
            program,
            output.status.code(),
            text.trim()
        ))
    }
}

/// A GUI subsystem binary has no console of its own; `--check` borrows the one
/// it was started from so its report is visible in a terminal.
pub fn attach_parent_console() {
    unsafe {
        AttachConsole(ATTACH_PARENT_PROCESS);
    }
}

pub fn is_elevated() -> bool {
    unsafe { IsUserAnAdmin() != 0 }
}

/// Starts a second copy of this executable with a UAC prompt and exits the
/// caller. Returns an error when the user declines the prompt.
pub fn relaunch_elevated() -> Result<(), String> {
    let exe = std::env::current_exe().map_err(|e| format!("找不到自身路径：{e}"))?;
    let exe_w = wide(&exe.to_string_lossy());
    let verb = wide("runas");
    let params = wide("--elevated");
    let result = unsafe {
        ShellExecuteW(
            std::ptr::null_mut(),
            verb.as_ptr(),
            exe_w.as_ptr(),
            params.as_ptr(),
            std::ptr::null(),
            SW_SHOWNORMAL,
        )
    };
    // ShellExecuteW returns a value > 32 on success
    if result as usize > 32 {
        Ok(())
    } else {
        Err("已取消提权（安装需要管理员权限）".into())
    }
}

// 广播 WM_SETTINGCHANGE，让已经打开的 Explorer 与新进程看到新的 PATH。
// 不广播的话，用户要注销一次才能在新终端里用到 winshell。
pub fn broadcast_environment_change() {
    let key = wide("Environment");
    let mut result: usize = 0;
    unsafe {
        SendMessageTimeoutW(
            HWND_BROADCAST as HWND,
            WM_SETTINGCHANGE,
            0 as WPARAM,
            key.as_ptr() as LPARAM,
            SMTO_ABORTIFHUNG,
            5000,
            &mut result,
        );
    }
}

/// `whoami` gives `MACHINE\user`, `whoami /user` gives the SID; both are needed
/// because sudoers.txt accepts either form.
pub fn current_account() -> (String, String) {
    let name = run("whoami", &[]).unwrap_or_default().trim().to_string();
    let sid = run("whoami", &["/user", "/fo", "csv", "/nh"])
        .ok()
        .and_then(|line| {
            line.split(',')
                .nth(1)
                .map(|s| s.trim().trim_matches('"').to_string())
        })
        .unwrap_or_default();
    (name, sid)
}

pub fn local_ipc_reachable() -> bool {
    std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .open(PIPE_NAME)
        .is_ok()
}

// ------------------------------------------------------------------ registry

mod registry {
    use winreg::enums::{HKEY_LOCAL_MACHINE, KEY_READ, KEY_WRITE, REG_EXPAND_SZ, REG_SZ};
    use winreg::RegKey;

    const ENVIRONMENT: &str = "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment";
    const APP_KEY: &str = "SOFTWARE\\WinShell";

    pub fn set_install_dir(dir: &str) -> Result<(), String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        let (key, _) = hklm
            .create_subkey(APP_KEY)
            .map_err(|e| format!("无法写入 HKLM\\{APP_KEY}：{e}"))?;
        key.set_value("InstallDir", &dir)
            .map_err(|e| format!("无法写入 InstallDir：{e}"))
    }

    pub fn install_dir() -> Option<String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        hklm.open_subkey(APP_KEY)
            .ok()?
            .get_value::<String, _>("InstallDir")
            .ok()
    }

    pub fn delete_app_key() -> Result<(), String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        hklm.delete_subkey_all(APP_KEY)
            .map_err(|e| format!("无法删除 HKLM\\{APP_KEY}：{e}"))
    }

    /// Reads the machine-wide PATH without expanding it, so unusual entries
    /// survive a round trip unchanged.
    fn read_path(key: &RegKey) -> (String, bool) {
        match key.get_raw_value("Path") {
            Ok(value) => {
                let expand = value.vtype == REG_EXPAND_SZ;
                match String::from_utf16(
                    &value.bytes
                        .chunks_exact(2)
                        .map(|c| u16::from_le_bytes([c[0], c[1]]))
                        .take_while(|c| *c != 0)
                        .collect::<Vec<u16>>(),
                ) {
                    Ok(text) => (text, expand),
                    Err(_) => (String::new(), expand),
                }
            }
            Err(_) => (String::new(), true),
        }
    }

    fn write_path(key: &RegKey, text: &str, expand: bool) -> Result<(), String> {
        let mut bytes: Vec<u8> = text.encode_utf16().flat_map(|c| c.to_le_bytes()).collect();
        bytes.extend_from_slice(&[0, 0]);
        let vtype = if expand { REG_EXPAND_SZ } else { REG_SZ };
        key.set_raw_value(
            "Path",
            &winreg::RegValue {
                bytes: bytes.into(),
                vtype,
            },
        )
        .map_err(|e| format!("无法写入系统 PATH：{e}"))
    }

    fn normalized(path: &str) -> String {
        path.trim().trim_end_matches('\\').to_ascii_lowercase()
    }

    pub fn path_contains(dir: &str) -> bool {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        let Ok(key) = hklm.open_subkey_with_flags(ENVIRONMENT, KEY_READ) else {
            return false;
        };
        let (path, _) = read_path(&key);
        let want = normalized(dir);
        path.split(';').any(|entry| normalized(entry) == want)
    }

    pub fn path_add(dir: &str) -> Result<(), String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        let key = hklm
            .open_subkey_with_flags(ENVIRONMENT, KEY_READ | KEY_WRITE)
            .map_err(|e| format!("无法打开系统环境变量键：{e}"))?;
        let (path, expand) = read_path(&key);
        let want = normalized(dir);
        if path.split(';').any(|entry| normalized(entry) == want) {
            return Ok(());
        }
        let updated = if path.trim().is_empty() {
            dir.to_string()
        } else {
            format!("{};{}", path.trim_end_matches(';'), dir)
        };
        write_path(&key, &updated, expand)
    }

    pub fn path_remove(dir: &str) -> Result<(), String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        let key = hklm
            .open_subkey_with_flags(ENVIRONMENT, KEY_READ | KEY_WRITE)
            .map_err(|e| format!("无法打开系统环境变量键：{e}"))?;
        let (path, expand) = read_path(&key);
        let want = normalized(dir);
        let kept: Vec<&str> = path
            .split(';')
            .filter(|entry| !entry.trim().is_empty() && normalized(entry) != want)
            .collect();
        if kept.len() == path.split(';').filter(|e| !e.trim().is_empty()).count() {
            return Ok(());
        }
        write_path(&key, &kept.join(";"), expand)
    }
}

pub use registry::{
    delete_app_key, install_dir as registered_install_dir, path_add, path_contains, path_remove,
    set_install_dir,
};
