# Windows on Arm (ARM64)

WinFace also builds and runs natively on **ARM64 Windows 11** (Snapdragon / Surface and similar).
The credential provider must be ARM64 because `LogonUI.exe` is an ARM64 process: an x64
`WinFaceCP.dll` cannot be loaded into it (the COM class factory fails with `0x800700C1`), so the
tile and the face HUD simply never appear.

## Requirements

- Visual Studio 2022 with the **MSVC v143 ARM64 build tools** component
- CMake 3.20+, .NET 8 SDK (ARM64 host)
- Inno Setup 6 (only for `WinFace-Setup-*.exe`)
- `third_party/onnxruntime-win-arm64-1.24.4/` (same version as the x64 folder, from the
  [ONNX Runtime releases](https://github.com/microsoft/onnxruntime/releases))
- `models/runtime/` exactly as for x64 (`w600k_r50.onnx` from InsightFace, the Apache 2.0 models,
  `canonical_face.bin`)

## Build

```powershell
cmake -S . -B build -A ARM64
cmake --build build --config Release
powershell -ExecutionPolicy Bypass -File .\install\install.ps1     # as administrator
```

`CMakeLists.txt` picks the ARM64 ONNX Runtime automatically when the toolchain targets ARM64.

The full installer (app + provider) is built with:

```powershell
powershell -ExecutionPolicy Bypass -File installer\build.ps1 -Version 1.1.0
```

This produces `dist\WinFace-Setup-1.1.0-arm64.exe` (the `.iss` sets
`ArchitecturesAllowed=arm64`, so it refuses to install on x64 / x86 PCs).

## Notes specific to the ARM64 build

- **Automatic updates are off.** GitHub only ships x64 installers; an auto-update would replace the
  ARM64 binaries with x64 ones and face unlock would stop working. The installer sets
  `HKCU\Software\WinFace\AutoUpdate = 0` and does not create the update-check task.
- **Windows Security prompt (CredUI).** `fgsetup.exe mode cred` enables the WinFace tile in
  "Windows Security" password prompts (CredUI) in addition to the lock screen; `mode nocred`
  turns it off again. CredUI runs as the user, not as SYSTEM, so it uses the user-scope DPAPI copy
  of the password (`%LOCALAPPDATA%\WinFace\secret.dpapi`, with a fallback copy in
  `%ProgramData%\WinFace\secret.dpapi`). UAC elevation prompts never accept third-party providers.
- **x64 PCs** keep using the x64 build; the ARM64 installer will not run there.
