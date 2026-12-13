// =============================================================================
// payload.rs — 安装包内嵌的二进制
//
// winshell.exe 与 winshelld.exe 通过 include_bytes! 编进安装器，安装时原样
// 写出，因此安装包是单文件、可离线分发。代价是：C 侧重新编译后必须重新
// 构建安装器，否则装出去的是旧程序——发布脚本的顺序不能颠倒。
// =============================================================================

use std::path::Path;

use crate::sys::{PAYLOAD_DAEMON, PAYLOAD_SHELL};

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
        let to = dir.join(name);
        std::fs::write(&to, data).map_err(|e| format!("无法写入 {}：{e}", to.display()))?;
    }
    Ok(())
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
