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
use std::os::windows::ffi::OsStringExt;
use std::process::Command;

use windows_sys::Win32::Foundation::{HWND, LPARAM, WPARAM};
use windows_sys::Win32::Globalization::{GetOEMCP, MultiByteToWideChar};
use windows_sys::Win32::Security::Authorization::{
    ConvertStringSidToSidW, GetNamedSecurityInfoW, SE_FILE_OBJECT,
};
use windows_sys::Win32::Security::{EqualSid, OWNER_SECURITY_INFORMATION};
use windows_sys::Win32::System::Com::CoTaskMemFree;
use windows_sys::Win32::System::Console::{AttachConsole, ATTACH_PARENT_PROCESS};
use windows_sys::Win32::System::SystemInformation::GetSystemDirectoryW;
use windows_sys::Win32::UI::Shell::{
    IsUserAnAdmin, SHGetKnownFolderPath, ShellExecuteW, FOLDERID_ProgramData,
    FOLDERID_ProgramFiles,
};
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
pub const PAYLOAD_UNINSTALLER: &str = "winshell-installer.exe";

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

/// `fs::canonicalize` on Windows returns an extended-length path such as
/// `\\?\C:\ProgramData\WinShell`.  Win32 security APIs accept that form, but
/// command-line tools such as `takeown.exe` are only guaranteed to understand
/// ordinary drive-qualified paths.  Always hand those to the system tools so
/// existing files (notably a SYSTEM-owned `audit.log` from an older install)
/// are actually processed.
fn plain_path_text(path: &std::path::Path) -> Result<String, String> {
    let raw = path
        .to_str()
        .ok_or_else(|| format!("路径包含 Windows 不支持的字符：{}", path.display()))?;
    if let Some(rest) = raw.strip_prefix(r"\\?\UNC\") {
        return Ok(format!(r"\\{rest}"));
    }
    if let Some(rest) = raw.strip_prefix(r"\\?\") {
        return Ok(rest.to_string());
    }
    if raw.starts_with(r"\\.\") || raw.starts_with(r"\\?\") {
        return Err(format!("路径不是普通文件系统路径：{}", path.display()));
    }
    Ok(raw.to_string())
}

/// 系统工具（icacls、schtasks、whoami 等）在中文 Windows 上按 OEM 代码页
/// 输出，直接当 UTF-8 解会变成乱码。先试 UTF-8，失败后按 OEM 代码页转成
/// UTF-16 再落回 UTF-8；这样英文系统与中文系统都不会出现替换字符。
fn decode_console(bytes: &[u8]) -> String {
    if bytes.is_empty() {
        return String::new();
    }
    if let Ok(text) = std::str::from_utf8(bytes) {
        return text.to_string();
    }
    let code_page = unsafe { GetOEMCP() };
    decode_with_code_page(bytes, code_page).unwrap_or_else(|| String::from_utf8_lossy(bytes).into_owned())
}

fn decode_with_code_page(bytes: &[u8], code_page: u32) -> Option<String> {
    let len = bytes.len();
    if len == 0 || len > u32::MAX as usize {
        return None;
    }
    let needed = unsafe {
        MultiByteToWideChar(
            code_page,
            0,
            bytes.as_ptr(),
            len as i32,
            std::ptr::null_mut(),
            0,
        )
    };
    if needed <= 0 {
        return None;
    }
    let mut buffer = vec![0u16; needed as usize];
    let written = unsafe {
        MultiByteToWideChar(
            code_page,
            0,
            bytes.as_ptr(),
            len as i32,
            buffer.as_mut_ptr(),
            needed,
        )
    };
    if written <= 0 {
        return None;
    }
    buffer.truncate(written as usize);
    Some(String::from_utf16_lossy(&buffer))
}

/// Runs a program and returns stdout+stderr. `Err` carries the exit code and
/// whatever the tool printed, so the GUI can show the real reason.
pub fn run(program: &str, args: &[&str]) -> Result<String, String> {
    if program.contains(['\\', '/', ':']) {
        return Err(format!("拒绝启动非系统目录中的工具：{program}"));
    }
    let mut system_dir = vec![0u16; 32768];
    let len = unsafe { GetSystemDirectoryW(system_dir.as_mut_ptr(), system_dir.len() as u32) };
    if len == 0 || len as usize >= system_dir.len() {
        return Err(format!("无法解析 System32 目录（Win32 错误 {}）", unsafe {
            windows_sys::Win32::Foundation::GetLastError()
        }));
    }
    let mut executable = std::ffi::OsString::from_wide(&system_dir[..len as usize]);
    executable.push("\\");
    executable.push(program);
    executable.push(".exe");
    let mut command = Command::new(executable);
    command.args(args).creation_flags(CREATE_NO_WINDOW);
    let output = command
        .output()
        .map_err(|e| format!("无法启动 {}：{e}", program))?;
    let mut text = decode_console(&output.stdout);
    let stderr = decode_console(&output.stderr);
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

/// A GUI subsystem binary has no console of its own; `--check` / `--install`
/// borrow the console it was started from so the report is visible in a
/// terminal. When stdout/stderr were redirected to a file or pipe the handles
/// are already valid, and AttachConsole would clobber them with console
/// handles — so only attach when both are absent.
pub fn attach_parent_console() {
    use windows_sys::Win32::System::Console::{GetStdHandle, STD_ERROR_HANDLE, STD_OUTPUT_HANDLE};
    fn missing(handle: windows_sys::Win32::Foundation::HANDLE) -> bool {
        handle.is_null() || handle as isize == -1
    }
    let out = unsafe { GetStdHandle(STD_OUTPUT_HANDLE) };
    let err = unsafe { GetStdHandle(STD_ERROR_HANDLE) };
    if missing(out) && missing(err) {
        unsafe {
            AttachConsole(ATTACH_PARENT_PROCESS);
        }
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

fn known_folder_path(
    folder: &windows_sys::core::GUID,
    name: &str,
) -> Result<std::path::PathBuf, String> {
    let mut path = std::ptr::null_mut();
    let hr = unsafe { SHGetKnownFolderPath(folder, 0, std::ptr::null_mut(), &mut path) };
    if hr < 0 || path.is_null() {
        return Err(format!("无法解析 Windows {name} 目录（HRESULT 0x{:08X}）", hr as u32));
    }
    let mut len = 0usize;
    unsafe {
        while *path.add(len) != 0 {
            len += 1;
        }
    }
    let value = unsafe { std::ffi::OsString::from_wide(std::slice::from_raw_parts(path, len)) };
    unsafe { CoTaskMemFree(path.cast()) };
    Ok(std::path::PathBuf::from(value))
}

/// Use Windows Known Folder APIs instead of inherited environment variables,
/// which a non-elevated parent process could override before the UAC relaunch.
pub fn program_data_dir() -> Result<std::path::PathBuf, String> {
    known_folder_path(&FOLDERID_ProgramData, "ProgramData")
}

pub fn program_files_dir() -> Result<std::path::PathBuf, String> {
    known_folder_path(&FOLDERID_ProgramFiles, "Program Files")
}

/// 把系统目录树的权限收敛为固定 SID 白名单：
///   - 所有者：BUILTIN\Administrators（提升后的进程可管理，过滤令牌无法改写）
///   - SYSTEM、Administrators：完全控制
///   - Users：读取与执行（任何账户都能运行 winshell.exe，Win+R 也能启动）
///
/// 关键细节：`icacls /grant ... (OI)(CI)` 的继承标志只对目录有意义；如果把
/// `/inheritance:r /T` 和授权写在同一条命令里，icacls 会先移除所有子文件的
/// 继承 ACE，又无法把 `(OI)(CI)` 套到文件上，结果是文件得到“空 DACL”，
/// 连管理员都被拒绝访问。正确做法：根目录单独授权（不带 /T），再让每个
/// 子项 `/reset` 重新继承根目录的 ACE。
pub fn secure_system_tree(path: &std::path::Path) -> Result<(), String> {
    let plain = plain_path_text(path)?;
    let text = plain.as_str();
    let plain_path = std::path::Path::new(text);
    // 旧版本留下的空 DACL 文件可能连管理员都打不开：icacls /setowner 本身
    // 也要受 DACL 检查（WRITE_OWNER），在坏文件上会“拒绝访问”，且所有者
    // 只隐式拥有 WRITE_DAC 而不是 WRITE_OWNER。takeown 会启用
    // SeTakeOwnershipPrivilege 绕过 DACL，把整树所有者直接交给
    // Administrators；之后的 /reset 才写得动每个文件的 DACL。
    // 参数顺序按 takeown 文档的语法（/A 在 /R 之前），避免部分版本把
    // /A 当成 /R 之后的未知参数而整条命令失败（此前错误又被 `let _` 吞掉）。
    let takeover = run("takeown", &["/F", text, "/A", "/R", "/D", "Y"]);
    run("icacls", &[text, "/reset", "/T"])?;
    run(
        "icacls",
        &[
            text,
            "/inheritance:r",
            "/grant:r",
            "*S-1-5-18:(OI)(CI)F",
            "*S-1-5-32-544:(OI)(CI)F",
            "*S-1-5-32-545:(OI)(CI)RX",
        ],
    )?;
    reset_descendants(plain_path)?;
    run("icacls", &[text, "/verify", "/T"])?;
    if verify_admin_owner(plain_path).is_err() {
        // Existing files created by the SYSTEM daemon (audit.log) can still be
        // owned by SYSTEM.  After the ACL reset Administrators has WRITE_OWNER
        // on the whole tree, so an explicit numeric-SID /setowner is a reliable
        // fallback even if takeown refused a path or skipped an open file.
        let _ = run(
            "icacls",
            &[text, "/setowner", "*S-1-5-32-544", "/T", "/C"],
        );
        if let Err(second_error) = verify_admin_owner(plain_path) {
            return Err(match takeover {
                Ok(_) => second_error,
                Err(takeover_error) => format!("{second_error}；takeown: {takeover_error}"),
            });
        }
    }
    Ok(())
}

/// 让根目录下的每一项重新继承根目录 DACL。对文件执行 `/reset` 会丢掉只属于
/// 目录的 (OI)(CI) 继承标志，得到正确的 `(I)(RX)` / `(I)(F)`。
fn reset_descendants(dir: &std::path::Path) -> Result<(), String> {
    let entries = std::fs::read_dir(dir)
        .map_err(|e| format!("无法读取目录 {}：{e}", dir.display()))?;
    for entry in entries {
        let entry = entry.map_err(|e| format!("无法读取目录项：{e}"))?;
        let child = entry.path();
        let meta = std::fs::symlink_metadata(&child)
            .map_err(|e| format!("无法检查 {}：{e}", child.display()))?;
        if meta.file_type().is_symlink() {
            return Err(format!("安全目录树包含重解析点：{}", child.display()));
        }
        let child_text = child
            .to_str()
            .ok_or_else(|| format!("路径包含 Windows 不支持的字符：{}", child.display()))?;
        run("icacls", &[child_text, "/reset"])?;
        if meta.is_dir() {
            reset_descendants(&child)?;
        }
    }
    Ok(())
}

fn verify_admin_owner(path: &std::path::Path) -> Result<(), String> {
    let path_wide = wide(&path.to_string_lossy());
    let sid_text = wide("S-1-5-32-544");
    let mut expected_sid = std::ptr::null_mut();
    let converted = unsafe { ConvertStringSidToSidW(sid_text.as_ptr(), &mut expected_sid) };
    if converted == 0 || expected_sid.is_null() {
        return Err("无法创建 Administrators SID 以验证安全目录所有者".into());
    }
    let mut owner = std::ptr::null_mut();
    let mut descriptor = std::ptr::null_mut();
    let error = unsafe {
        GetNamedSecurityInfoW(
            path_wide.as_ptr(),
            SE_FILE_OBJECT,
            OWNER_SECURITY_INFORMATION,
            &mut owner,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            &mut descriptor,
        )
    };
    let matches = error == 0 && !owner.is_null() && unsafe { EqualSid(owner, expected_sid) != 0 };
    if !descriptor.is_null() {
        unsafe { windows_sys::Win32::Foundation::LocalFree(descriptor.cast()) };
    }
    unsafe { windows_sys::Win32::Foundation::LocalFree(expected_sid.cast()) };
    if !matches {
        return Err(format!(
            "安全对象所有者不是 Administrators 或读取失败（{}，Win32 错误 {error}）",
            path.display()
        ));
    }
    let metadata = std::fs::symlink_metadata(path)
        .map_err(|e| format!("无法枚举安全目录 {}：{e}", path.display()))?;
    if metadata.file_type().is_symlink() {
        return Err(format!("安全目录树包含重解析点：{}", path.display()));
    }
    if metadata.is_dir() {
        for entry in std::fs::read_dir(path)
            .map_err(|e| format!("无法枚举安全目录 {}：{e}", path.display()))?
        {
            let entry = entry.map_err(|e| format!("无法读取安全目录项：{e}"))?;
            verify_admin_owner(&entry.path())?;
        }
    }
    Ok(())
}

// ------------------------------------------------------------------ registry

mod registry {
    use winreg::enums::{HKEY_LOCAL_MACHINE, KEY_READ, KEY_WRITE, REG_EXPAND_SZ, REG_SZ};
    use winreg::RegKey;

    const ENVIRONMENT: &str = "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment";
    const APP_KEY: &str = "SOFTWARE\\WinShell";
    const APP_PATHS_KEY: &str = "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\winshell.exe";
    const UNINSTALL_KEY: &str =
        "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WinShell";

    pub fn set_install_dir(dir: &str) -> Result<(), String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        let (key, _) = hklm
            .create_subkey(APP_KEY)
            .map_err(|e| format!("无法写入 HKLM\\{APP_KEY}：{e}"))?;
        key.set_value("InstallDir", &dir)
            .map_err(|e| format!("无法写入 InstallDir：{e}"))?;
        key.set_value("Version", &env!("CARGO_PKG_VERSION"))
            .map_err(|e| format!("无法写入 Version：{e}"))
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

    /// App Paths 让“运行”对话框与开始菜单搜索在 PATH 刷新前也能直接解析
    /// `WinShell`，同时告诉 Explorer 可执行文件的完整位置。
    pub fn set_app_path(exe: &str, dir: &str) -> Result<(), String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        let (key, _) = hklm
            .create_subkey(APP_PATHS_KEY)
            .map_err(|e| format!("无法写入 App Paths 注册表项：{e}"))?;
        key.set_value("", &exe)
            .map_err(|e| format!("无法写入 App Paths 默认值：{e}"))?;
        key.set_value("Path", &dir)
            .map_err(|e| format!("无法写入 App Paths Path：{e}"))
    }

    pub fn app_path() -> Option<String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        hklm.open_subkey(APP_PATHS_KEY)
            .ok()?
            .get_value::<String, _>("")
            .ok()
    }

    pub fn remove_app_path() -> Result<(), String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        match hklm.delete_subkey_all(APP_PATHS_KEY) {
            Ok(()) => Ok(()),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(()),
            Err(error) => Err(format!("无法删除 App Paths 注册表项：{error}")),
        }
    }

    /// Windows“设置 → 应用 → 已安装的应用”与经典控制面板“程序和功能”都读取
    /// 这个键。卸载器单独放在 ProgramData\WinShell：卸载时即使删除整个安装
    /// 目录也不影响正在运行的卸载器，同时不依赖用户下载目录里还留着安装包。
    pub fn set_uninstall_entry(
        install_dir: &str,
        shell_exe: &str,
        uninstaller_exe: &str,
        estimated_kb: u32,
        install_date: &str,
    ) -> Result<(), String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        let (key, _) = hklm
            .create_subkey(UNINSTALL_KEY)
            .map_err(|e| format!("无法写入应用列表注册表项 HKLM\\{UNINSTALL_KEY}：{e}"))?;
        let uninstall_string = format!("\"{uninstaller_exe}\" --uninstall");
        key.set_value("DisplayName", &"WinShell")
            .map_err(|e| format!("无法写入应用列表 DisplayName：{e}"))?;
        key.set_value("DisplayVersion", &env!("CARGO_PKG_VERSION"))
            .map_err(|e| format!("无法写入应用列表 DisplayVersion：{e}"))?;
        key.set_value("Publisher", &"YunFan")
            .map_err(|e| format!("无法写入应用列表 Publisher：{e}"))?;
        key.set_value("DisplayIcon", &format!("\"{shell_exe}\",0"))
            .map_err(|e| format!("无法写入应用列表 DisplayIcon：{e}"))?;
        key.set_value("InstallLocation", &install_dir)
            .map_err(|e| format!("无法写入应用列表 InstallLocation：{e}"))?;
        key.set_value("UninstallString", &uninstall_string)
            .map_err(|e| format!("无法写入应用列表 UninstallString：{e}"))?;
        key.set_value("QuietUninstallString", &uninstall_string)
            .map_err(|e| format!("无法写入应用列表 QuietUninstallString：{e}"))?;
        key.set_value("URLInfoAbout", &"https://github.com/yunfan007/winshell")
            .map_err(|e| format!("无法写入应用列表 URLInfoAbout：{e}"))?;
        key.set_value("HelpLink", &"https://github.com/yunfan007/winshell")
            .map_err(|e| format!("无法写入应用列表 HelpLink：{e}"))?;
        key.set_value("InstallDate", &install_date)
            .map_err(|e| format!("无法写入应用列表 InstallDate：{e}"))?;
        key.set_value("EstimatedSize", &estimated_kb)
            .map_err(|e| format!("无法写入应用列表 EstimatedSize：{e}"))?;
        key.set_value("NoModify", &1u32)
            .map_err(|e| format!("无法写入应用列表 NoModify：{e}"))?;
        key.set_value("NoRepair", &1u32)
            .map_err(|e| format!("无法写入应用列表 NoRepair：{e}"))
    }

    pub fn uninstall_string() -> Option<String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        hklm.open_subkey(UNINSTALL_KEY)
            .ok()?
            .get_value::<String, _>("UninstallString")
            .ok()
    }

    pub fn remove_uninstall_entry() -> Result<(), String> {
        let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
        match hklm.delete_subkey_all(UNINSTALL_KEY) {
            Ok(()) => Ok(()),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(()),
            Err(error) => Err(format!(
                "无法删除应用列表注册表项 HKLM\\{UNINSTALL_KEY}：{error}"
            )),
        }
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
    app_path, delete_app_key, install_dir as registered_install_dir, path_add, path_contains,
    path_remove, remove_app_path, remove_uninstall_entry, set_app_path, set_install_dir,
    set_uninstall_entry, uninstall_string,
};

#[cfg(test)]
mod tests {
    use super::plain_path_text;
    use std::path::Path;

    #[test]
    fn strips_verbatim_drive_prefix_for_system_tools() {
        assert_eq!(
            plain_path_text(Path::new(r"\\?\C:\ProgramData\WinShell")).unwrap(),
            r"C:\ProgramData\WinShell"
        );
        assert_eq!(
            plain_path_text(Path::new(r"\\?\UNC\server\share\WinShell")).unwrap(),
            r"\\server\share\WinShell"
        );
        assert_eq!(
            plain_path_text(Path::new(r"C:\Program Files\WinShell")).unwrap(),
            r"C:\Program Files\WinShell"
        );
        assert!(plain_path_text(Path::new(r"\\.\PhysicalDrive0")).is_err());
    }
}
