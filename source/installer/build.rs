//! Compiles the icon + version resource for the installer executable.
//!
//! The installer is built for the GNU Rust toolchain (`x86_64-pc-windows-gnu`),
//! so the resource compiler is GNU `windres` (shipped with the same MinGW-w64
//! GCC toolchain that builds WinShell itself) instead of the Windows SDK
//! `rc.exe`. No Visual Studio / Windows SDK component is needed for the build.
//!
//! `windres.exe` is located at build time: `WINDRES_EXE` first, then `PATH`
//! (the portable GCC bin directory installed by the toolchain script is on
//! PATH), then the default per-user toolchain location. When it is missing the
//! build still succeeds (the window icon set at runtime still works), but a
//! warning makes the missing Explorer icon loud instead of silent.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

fn is_file(p: &Path) -> bool {
    p.is_file()
}

fn find_in_path(names: &[&str]) -> Option<PathBuf> {
    let path = env::var_os("PATH")?;
    for dir in env::split_paths(&path) {
        for name in names {
            let cand = dir.join(name);
            if is_file(&cand) {
                return Some(cand);
            }
        }
    }
    None
}

fn find_windres() -> Option<PathBuf> {
    if let Ok(explicit) = env::var("WINDRES_EXE") {
        let p = PathBuf::from(explicit);
        if is_file(&p) {
            return Some(p);
        }
    }
    // Prefer the x86_64-w64-mingw32-prefixed name so a foreign 32-bit
    // windres earlier on PATH cannot be picked by accident.
    if let Some(p) = find_in_path(&["x86_64-w64-mingw32-windres.exe", "windres.exe"]) {
        return Some(p);
    }
    // Portable per-user GCC toolchain installed by install-toolchains.ps1.
    if let Some(local) = env::var_os("LOCALAPPDATA") {
        let cand = PathBuf::from(local)
            .join("WinShell")
            .join("toolchains")
            .join("gcc")
            .join("mingw64")
            .join("bin")
            .join("windres.exe");
        if is_file(&cand) {
            return Some(cand);
        }
    }
    None
}

fn main() {
    println!("cargo:rerun-if-changed=assets/icon_rgba.bin");
    println!("cargo:rerun-if-env-changed=WINDRES_EXE");
    println!("cargo:rerun-if-changed=../assets/winshell.ico");
    // 载荷被 include_bytes! 编进安装器：它们变了必须重新编译
    println!("cargo:rerun-if-changed=../build/winshell.exe");
    println!("cargo:rerun-if-changed=../build/winshelld.exe");

    let _out_dir = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR"));
    let icon = fs::canonicalize("../assets/winshell.ico").expect("assets/winshell.ico");

    // windres / the linker can stumble over non-ASCII paths in some locales:
    // stage the .rc, the .ico, the manifest and the .res in an ASCII-only temp
    // directory and hand that object to the linker.
    let stage = env::temp_dir().join("winshell-installer-res");
    fs::create_dir_all(&stage).expect("create resource staging dir");
    let icon_stage = stage.join("winshell.ico");
    fs::copy(&icon, &icon_stage).expect("stage icon");
    let rc_path = stage.join("installer.rc");
    let res_path = stage.join("installer-res.o");
    let manifest_path = stage.join("installer.manifest");
    // 安装器默认以管理员身份启动：双击安装包直接弹 UAC，而不是先开一个
    // 普通权限窗口再让用户点“以管理员身份重新启动”。同时声明 PerMonitorV2
    // DPI 感知，避免高分屏上文字发虚。
    let manifest = r#"<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity version="1.3.0.0" processorArchitecture="amd64" name="WinShell.Installer" type="win32"/>
  <description>WinShell installer</description>
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3">
    <security>
      <requestedPrivileges>
        <requestedExecutionLevel level="requireAdministrator" uiAccess="false"/>
      </requestedPrivileges>
    </security>
  </trustInfo>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application>
      <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/>
    </application>
  </compatibility>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
    </windowsSettings>
  </application>
</assembly>
"#;
    fs::write(&manifest_path, manifest).expect("write installer.manifest");

    // No `#include <windows.h>` here: windres is invoked without any SDK include
    // path, so the resource script is self-contained. The VERSIONINFO keywords
    // take plain numbers, which is all we need.
    let rc_text = format!(
        "1 VERSIONINFO\n\
          FILEVERSION    1,3,0,0\n\
          PRODUCTVERSION 1,3,0,0\n\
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
                     VALUE \"FileVersion\",      \"1.3.0.0\"\n\
                     VALUE \"InternalName\",     \"winshell-installer\"\n\
                     VALUE \"OriginalFilename\", \"winshell-installer.exe\"\n\
                     VALUE \"ProductName\",      \"WinShell\"\n\
                     VALUE \"ProductVersion\",   \"1.3.0.0\"\n\
                     VALUE \"LegalCopyright\",   \"MIT License\"\n\
                 END\n\
             END\n\
             BLOCK \"VarFileInfo\"\n\
             BEGIN\n\
                 VALUE \"Translation\", 0x409, 1200\n\
             END\n\
         END\n\
         1 ICON \"{icon}\"\n\
         1 24 \"{manifest}\"\n",
        // windres treats backslashes in string literals as C escapes (`\t`
        // becomes a tab), so a Windows path has to be doubled.
        icon = icon_stage.display().to_string().replace('\\', "\\\\"),
        manifest = manifest_path.display().to_string().replace('\\', "\\\\")
    );
    fs::write(&rc_path, rc_text).expect("write installer.rc");

    match find_windres() {
        Some(windres) => {
            let status = Command::new(&windres)
                .arg("--input")
                .arg(&rc_path)
                .arg("--output")
                .arg(&res_path)
                .arg("--output-format=coff")
                // 64-bit COFF object regardless of the host windres default.
                .arg("--target=pe-x86-64")
                .status()
                .expect("run windres");
            if status.success() {
                println!("cargo:rustc-link-arg-bins={}", res_path.display());
            } else {
                println!("cargo:warning=windres failed; installer will ship without an icon");
            }
        }
        None => {
            println!("cargo:warning=windres not found; installer will ship without an Explorer icon");
        }
    }
}