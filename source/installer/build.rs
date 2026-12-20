//! Compiles the icon + version resource for the installer executable.
//!
//! `rc.exe` comes with the Windows SDK rather than the Rust toolchain, so it is
//! located at build time: `RC_EXE` first, then the SDK directory that `vcvars`
//! exports, then a scan of the standard Windows Kits tree. When it is missing
//! the build still succeeds (the window icon set at runtime still works), but a
//! warning makes the missing Explorer icon loud instead of silent.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

fn find_rc() -> Option<PathBuf> {
    if let Ok(explicit) = env::var("RC_EXE") {
        let p = PathBuf::from(explicit);
        if p.is_file() {
            return Some(p);
        }
    }
    if let Ok(bin) = env::var("WindowsSdkBinPath") {
        let cand = Path::new(&bin).join("x64").join("rc.exe");
        if cand.is_file() {
            return Some(cand);
        }
    }
    // SDK 根目录从 Windows 环境读取，不写死系统盘路径，避免系统盘
    // 或 Program Files 目录被重定向时构建失败。
    let kits = env::var_os("ProgramFiles(x86)")
        .or_else(|| env::var_os("ProgramFiles"))
        .map(PathBuf::from)
        .map(|p| p.join("Windows Kits").join("10").join("bin"));
    let mut best: Option<(String, PathBuf)> = None;
    if let Some(kits) = kits {
        if let Ok(entries) = fs::read_dir(kits) {
            for entry in entries.flatten() {
                let cand = entry.path().join("x64").join("rc.exe");
                if cand.is_file() {
                    let key = entry.file_name().to_string_lossy().into_owned();
                    if best.as_ref().map(|(k, _)| key > *k).unwrap_or(true) {
                        best = Some((key, cand));
                    }
                }
            }
        }
    }
    best.map(|(_, p)| p)
}

fn main() {
    println!("cargo:rerun-if-changed=assets/icon_rgba.bin");
    println!("cargo:rerun-if-env-changed=RC_EXE");
    println!("cargo:rerun-if-changed=../assets/winshell.ico");
    // 载荷被 include_bytes! 编进安装器：它们变了必须重新编译
    println!("cargo:rerun-if-changed=../build/winshell.exe");
    println!("cargo:rerun-if-changed=../build/winshelld.exe");

    let out_dir = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR"));
    let _ = &out_dir; // kept for diagnostics; the .res lives in the ASCII stage
    let icon = fs::canonicalize("../assets/winshell.ico").expect("assets/winshell.ico");

    // rc.exe cannot open paths that contain non-ASCII characters: it reports
    // "could not open ..." and prints a truncated path. This project may well
    // live under such a directory, so stage the .rc, the .ico and the .res in an
    // ASCII-only temp directory and hand that .res to the linker.
    let stage = env::temp_dir().join("winshell-installer-res");
    fs::create_dir_all(&stage).expect("create resource staging dir");
    let icon_stage = stage.join("winshell.ico");
    fs::copy(&icon, &icon_stage).expect("stage icon");
    let rc_path = stage.join("installer.rc");
    let res_path = stage.join("installer.res");

    // No `#include <windows.h>` here: cargo does not run under vcvars, so the SDK
    // include path is not in the environment and rc.exe could not resolve it.
    // The VERSIONINFO keywords take plain numbers, which is all we need.
    let rc_text = format!(
        "1 VERSIONINFO\n\
          FILEVERSION    1,1,0,0\n\
          PRODUCTVERSION 1,1,0,0\n\
          FILEFLAGSMASK  0x3fL\n\
          FILEFLAGS      0\n\
          FILEOS         0x40004L\n\
          FILETYPE       0x1L\n\
          FILESUBTYPE    0x0L\n\
         BEGIN\n\
             BLOCK \"StringFileInfo\"\n\
             BEGIN\n\
                 BLOCK \"040904B0\"\n\
                 BEGIN\n\
                     VALUE \"CompanyName\",      \"WinShell\"\n\
                     VALUE \"FileDescription\",  \"WinShell installer\"\n\
                     VALUE \"FileVersion\",      \"1.1.0.0\"\n\
                     VALUE \"InternalName\",     \"winshell-installer\"\n\
                     VALUE \"OriginalFilename\", \"winshell-installer.exe\"\n\
                     VALUE \"ProductName\",      \"WinShell\"\n\
                     VALUE \"ProductVersion\",   \"1.1.0.0\"\n\
                     VALUE \"LegalCopyright\",   \"MIT License\"\n\
                 END\n\
             END\n\
             BLOCK \"VarFileInfo\"\n\
             BEGIN\n\
                 VALUE \"Translation\", 0x409, 1200\n\
             END\n\
         END\n\
         1 ICON \"{}\"\n",
        // rc treats backslashes in the .rc as C escapes (`\t` becomes a tab),
        // so a Windows path has to be doubled before it is written out
        icon_stage.display().to_string().replace('\\', "\\\\")
    );
    fs::write(&rc_path, rc_text).expect("write installer.rc");

    match find_rc() {
        Some(rc) => {
            let status = Command::new(&rc)
                .arg("/nologo")
                .arg(format!("/fo{}", res_path.display()))
                .arg(&rc_path)
                .status()
                .expect("run rc.exe");
            if status.success() {
                println!("cargo:rustc-link-arg-bins={}", res_path.display());
            } else {
                println!("cargo:warning=rc.exe failed; installer will ship without an icon");
            }
        }
        None => {
            println!("cargo:warning=rc.exe not found; installer will ship without an Explorer icon");
        }
    }
}
