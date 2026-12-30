# MediaWidget

Minimal iOS-style `1:1` square desktop media controller for Windows 11, built in native C++ (Win32 + Direct2D + WIC + C++/WinRT).

## Features
- Borderless `1:1` rounded square card (`WS_EX_LAYERED`, per-pixel alpha, centered aspect-fill album cover)
- Anchored to desktop layer (`Progman` / `WorkerW` owner + `HWND_BOTTOM`, survives `explorer.exe` restarts and stays visible on `Win + D`)
- Live SMTC + AIMP support (`AIMP2_RemoteInfo` / `WM_AIMP_PROPERTY` live position/duration sync + playlist duration fallback, handles large 3000×3000+ album art)
- Centered `Previous`, `Play/Pause`, and `Next` controls with circular progress ring and smooth hover fade (stays visible when paused or without artwork)
- Drag to move, edge/corner drag to resize locked to `1:1`, double-click to focus the active player (`AIMP`, `Zen`, `Spotify`, UWP/Win32 apps)
- Native Windows 11 dark-mode right-click menu:
  - Open player, `1:1` size presets (`140`–`320px`), toggle border (off by default), hide when idle, lock position & size, auto-start with Windows (auto-syncs moved `.exe` path)

## Build
Requires `clang++` (e.g. from Windhawk's LLVM/MinGW toolchain):
```powershell
.\build.ps1
```
