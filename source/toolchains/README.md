# WinShell Toolchains

This folder keeps both toolchain scripts next to the generated `offline-toolchains` media directory.

## Prepare media on a connected PC

```powershell
pwsh -NoProfile -File .\source\toolchains\prepare-offline-toolchains.ps1
```

## Install on the target PC

Copy this entire `toolchains` folder to the target Windows x64 PC. Use its built-in Windows PowerShell to check the media:

```powershell
powershell.exe -NoProfile -File .\source\toolchains\install-toolchains.ps1 -CheckOnly
```

Then run the same installer to install PowerShell 7, GCC 16.2/MinGW-w64 (with `windres`), and, for the Rust installer, Rust/Cargo plus MSVC/Windows SDK. Administrator rights are only needed when the Visual Studio Build Tools offline layout has to be installed; GCC, PowerShell 7 and Rust go under the current user's profile:

```powershell
powershell.exe -NoProfile -File .\source\toolchains\install-toolchains.ps1
```

GCC is the x64 WinLibs UCRT package (without the optional LLVM bundle); the bundled 7-Zip CLI is included for offline extraction. It is extracted to `%LOCALAPPDATA%\WinShell\toolchains\gcc\mingw64` and its `bin` directory is appended to the user `PATH`. `build.ps1` treats this portable GCC as the default C23 compiler and falls back to it when `gcc` is not on `PATH`. MSVC/Windows SDK remain in the bundle only as the Rust MSVC linker/SDK. Lean is not included. TeX is only detected and is never installed or updated.