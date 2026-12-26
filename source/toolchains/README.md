# WinShell Toolchains

This folder keeps both toolchain scripts next to the generated `offline-toolchains` media directory. Every toolchain in the bundle is GCC-based: no Visual Studio, MSVC, or Windows SDK component is downloaded or installed.

## Prepare media on a connected PC

Prerequisites on the preparing PC: PowerShell 7, 7-Zip installed under `Program Files\7-Zip`, and the GNU-hosted Rust toolchain (`rustup toolchain install stable-x86_64-pc-windows-gnu --profile minimal`).

```powershell
pwsh -NoProfile -File .\source\toolchains\prepare-offline-toolchains.ps1
```

The script reuses existing archives in the bundle (or downloads PowerShell 7 x64 portable and WinLibs GCC 16.2), bundles the 7-Zip CLI extractor, and packs the installed `stable-x86_64-pc-windows-gnu` toolchain (rustc + cargo) into `offline-toolchains\rust\rust-stable-gnu-portable.zip`. Any stale `visual-studio` / `downloads` directories and the old MSVC Rust archive are removed from the bundle. A `manifest.json` with SHA-256 hashes is regenerated at the end.

## Install on the target PC

Copy this entire `toolchains` folder to the target Windows x64 PC. Use its built-in Windows PowerShell to check the media:

```powershell
powershell.exe -NoProfile -File .\source\toolchains\install-toolchains.ps1 -CheckOnly
```

Then run the same installer to install PowerShell 7, GCC 16.2/MinGW-w64 (with `windres`), and the GNU-hosted Rust/Cargo toolchain. Everything goes under the current user's profile, so no administrator rights are needed:

```powershell
powershell.exe -NoProfile -File .\source\toolchains\install-toolchains.ps1
```

Add `-BuildAfterInstall` to build the C shell/daemon and the Rust installer right away via `build-menu.ps1`.

GCC is the x64 WinLibs UCRT package (without the optional LLVM bundle); the bundled 7-Zip CLI is included for offline extraction. It is extracted to `%LOCALAPPDATA%\WinShell\toolchains\gcc\mingw64`. Rust is extracted to `%LOCALAPPDATA%\WinShell\toolchains\rust-stable-gnu`. Both `bin` directories are prepended to the user `PATH`, so `gcc`, `windres`, `cargo` and `rustc` resolve to the GCC-based toolchain. The installer's `rust-toolchain.toml` pins `stable-x86_64-pc-windows-gnu`; its `build.rs` uses `windres` and the GCC linker. `build-menu.ps1` selects an ASCII-only `CARGO_TARGET_DIR` automatically because MinGW `dlltool` cannot handle non-ASCII output paths. Lean is not included. TeX is only detected and is never installed or updated.