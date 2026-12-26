// =============================================================================
// payload.rs — 安装包内嵌的二进制
//
// winshell.exe 与 winshelld.exe 通过 include_bytes! 编进安装器，安装时原样
// 写出，因此安装包是单文件、可离线分发。代价是：C 侧重新编译后必须重新
// 构建安装器，否则装出去的是旧程序——发布脚本的顺序不能颠倒。
// =============================================================================

use std::path::Path;
use std::time::{SystemTime, UNIX_EPOCH};

use crate::sys::{PAYLOAD_DAEMON, PAYLOAD_SHELL, PAYLOAD_UNINSTALLER};

pub static SHELL: &[u8] = include_bytes!(concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/../build/winshell.exe"
));
pub static DAEMON: &[u8] = include_bytes!(concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/../build/winshelld.exe"
));

/// 把两个载荷写到 `dir` 下；已存在的文件会被覆盖。
pub fn write_all(dir: &Path) -> Result<(), String> {
    for (name, data) in [(PAYLOAD_SHELL, SHELL), (PAYLOAD_DAEMON, DAEMON)] {
        write_one(&dir.join(name), data)?;
    }
    Ok(())
}

/// 把当前安装程序复制到数据目录作为卸载器。注册到 Windows 应用列表的
/// `UninstallString` 指向它；卸载器运行时位于 ProgramData，因此卸载过程
/// 可以完整删除 Program Files 安装目录，也不会因为用户删掉下载目录里的
/// setup.exe 而失去卸载入口。
pub fn write_uninstaller(dir: &Path) -> Result<(), String> {
    let current = std::env::current_exe()
        .map_err(|e| format!("无法定位当前安装程序：{e}"))?;
    let target = dir.join(PAYLOAD_UNINSTALLER);
    let (Ok(current_canon), Ok(target_canon)) =
        (std::fs::canonicalize(&current), std::fs::canonicalize(&target))
    else {
        let bytes = std::fs::read(&current)
            .map_err(|e| format!("无法读取当前安装程序 {}：{e}", current.display()))?;
        return write_one(&target, &bytes);
    };
    if current_canon == target_canon {
        return Ok(());
    }
    let bytes = std::fs::read(&current)
        .map_err(|e| format!("无法读取当前安装程序 {}：{e}", current.display()))?;
    write_one(&target, &bytes)
}

fn write_one(to: &Path, data: &[u8]) -> Result<(), String> {
    let stamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let name = to.file_name().unwrap_or_default().to_string_lossy();
    let temp = to.with_file_name(format!(".{name}.{}.{}.tmp", std::process::id(), stamp));
    std::fs::write(&temp, data)
        .map_err(|e| format!("无法写入临时载荷 {}：{e}", temp.display()))?;

    if to.exists() {
        let metadata = std::fs::metadata(to)
            .map_err(|e| format!("无法检查现有载荷 {}：{e}", to.display()))?;
        if metadata.permissions().readonly() {
            let mut permissions = metadata.permissions();
            permissions.set_readonly(false);
            std::fs::set_permissions(to, permissions)
                .map_err(|e| format!("无法清除现有载荷只读属性 {}：{e}", to.display()))?;
        }
        // Replacing instead of truncating also removes stale NTFS alternate
        // streams such as the mode metadata written by WinShell's chmod.
        if let Err(error) = std::fs::remove_file(to) {
            let _ = std::fs::remove_file(&temp);
            let hint = if error.raw_os_error() == Some(5) {
                "（拒绝访问；请确认安装器已通过 UAC 提权，并关闭正在运行的 WinShell 窗口后重试）"
            } else {
                ""
            };
            return Err(format!("无法替换现有载荷 {}：{error}{hint}", to.display()));
        }
    }
    if let Err(error) = std::fs::rename(&temp, to) {
        let _ = std::fs::remove_file(&temp);
        return Err(format!("无法安装载荷 {}：{error}", to.display()));
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::write_one;
    use std::time::{SystemTime, UNIX_EPOCH};

    #[test]
    fn replaces_read_only_existing_payload() {
        let root = std::env::temp_dir().join(format!(
            "winshell-readonly-{}-{}",
            std::process::id(),
            SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos()
        ));
        std::fs::create_dir(&root).unwrap();
        struct Cleanup(std::path::PathBuf);
        impl Drop for Cleanup {
            fn drop(&mut self) { let _ = std::fs::remove_dir_all(&self.0); }
        }
        let _cleanup = Cleanup(root.clone());
        let target = root.join("winshell.exe");
        std::fs::write(&target, b"old payload").unwrap();
        let mut permissions = std::fs::metadata(&target).unwrap().permissions();
        permissions.set_readonly(true);
        std::fs::set_permissions(&target, permissions).unwrap();
        assert!(
            std::fs::write(&target, b"old direct-write behavior").is_err(),
            "baseline direct overwrite should fail on a read-only Windows target"
        );

        write_one(&target, b"new payload").unwrap();

        assert_eq!(std::fs::read(&target).unwrap(), b"new payload");
        assert!(!std::fs::metadata(&target).unwrap().permissions().readonly());
        assert_eq!(
            std::fs::read_dir(&root).unwrap().count(),
            1,
            "no temporary file should be left behind"
        );
    }
}

/// 载荷的摘要，界面与安装日志里用来证明装的到底是哪一版。
pub fn describe() -> String {
    format!(
        "内嵌 {} {} KB / {} {} KB",
        PAYLOAD_SHELL,
        SHELL.len() / 1024,
        PAYLOAD_DAEMON,
        DAEMON.len() / 1024
    )
}
