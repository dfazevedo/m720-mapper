# M720 Mapper

[Português do Brasil](README.pt-BR.md)

Ultra-lightweight pure-Win32 Windows x64 mapper for the Logitech M720 Triathlon paired via Bluetooth LE (PID B015).

Logitech manufactures the M720 Triathlon mouse. M720 Mapper is an independent project with no affiliation with Logitech.

| Button | Shortcut |
| --- | --- |
| Forward | Ctrl+C |
| Back | Ctrl+V |
| Thumb / gesture | Print Screen |

Middle click, wheel tilt, and scrolling keep their default behavior. Print Screen follows Windows settings.

## Quick install (personal & corporate laptops)

Download `M720Mapper.exe` from the latest GitHub Release and run it from Command Prompt or PowerShell — **no administrator privileges, no runtime, and no PowerShell scripts required**:

```powershell
.\M720Mapper.exe --install
```

This copies `M720Mapper.exe` to `%LOCALAPPDATA%\M720Mapper`, registers per-user auto-start under `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`, and launches it silently in the background.

To self-update directly to the latest GitHub Release (downloads, verifies SHA-256, stops the running instance, swaps the binary, and restarts):

```powershell
& "$env:LOCALAPPDATA\M720Mapper\M720Mapper.exe" --update
```

To stop and remove it cleanly:

```powershell
.\M720Mapper.exe --uninstall
```

(The optional PowerShell scripts in `scripts/` remain available as well.)

## Commands

```powershell
.\M720Mapper.exe                  # Run hidden in background
.\M720Mapper.exe --install        # Install to %LOCALAPPDATA%\M720Mapper, enable startup, and start
.\M720Mapper.exe --update         # Self-update from the latest GitHub Release (verifies SHA-256)
.\M720Mapper.exe --update --force # Re-download and reinstall the latest release even if unchanged
.\M720Mapper.exe --uninstall      # Stop, disable startup, and remove installed binary
.\M720Mapper.exe --version        # Print version
.\M720Mapper.exe --status         # Check session status (0=active, 1=waiting, 3=stopped, 4=initializing, 2=error)
.\M720Mapper.exe --stop           # Restore button reporting and stop gracefully
.\M720Mapper.exe --run            # Run in foreground and echo logs
.\M720Mapper.exe --diagnose       # Read-only HID++ (0xFF43) interface check
.\M720Mapper.exe --probe          # Query HID++ version and button reporting state
.\M720Mapper.exe --listen 30      # Log already-diverted button presses (1-120s)
```

Logs are written to `%LOCALAPPDATA%\M720Mapper\Mapper.log` (1 MiB cap with `.1` rotation).

## How v4 works

- **Kernel HOGP HID++ transport (`0xFF43 / 0x0202`, zero `BluetoothApis.dll`):** communicates directly with the M720's Windows kernel Bluetooth LE HID++ collection (`HidBthLE`, 20-byte HID++ 2.0 long reports via overlapped `ReadFile`/`WriteFile` and `hid.dll`) — the same transport used by Logi Options+. This eliminates the legacy vendor GATT (`00010001`) silent-notification freeze that occurred after lid close/open, Modern Standby, or Easy-Switch cycles.
- **Pure Win32 (zero WinRT, zero COM projections, zero SetupAPI, zero Shell32):** uses `cfgmgr32.dll` (`DevCreateObjectQuery`, `CM_Get_Device_Interface_ListW`, `CM_Register_Notification`), `hid.dll`, `PowrProf.dll`, `Wtsapi32.dll`, `User32.dll`, and `Advapi32.dll` with static CRT linking.
- **Fast Easy-Switch & lid/resume recovery:** caches the HID++ device path, `0x1B04` feature index, and baseline snapshot per BLE address; wakes immediately via on-demand Raw Input (0% CPU while armed), HID++ `0x1D4B` wireless reconnect notifications, `GUID_LIDSWITCH_STATE_CHANGE`, `GUID_CONSOLE_DISPLAY_STATE`, `PowerRegisterSuspendResumeNotification`, and `WTS_SESSION_UNLOCK`. Re-arms in **~125 ms** after lid open/resume and **~170 ms** on Easy-Switch.
  - *Note on M720 hardware:* the M720's `0x1B04` divert flag is volatile in mouse RAM and clears on every Easy-Switch channel change, so a click sent during the ~170 ms re-arm window still triggers the mouse's factory default.
- **Corporate-ready:** single standalone `.exe` (~472 KB), non-elevated user-level execution, scan-coded `SendInput` events (`MapVirtualKeyW`) for compatibility with RDP/VDI/terminals. Note that Windows UIPI still blocks synthetic keystrokes sent from a non-elevated process to elevated (Administrator) windows.

## Measured on Windows 11 x64

| Metric | Legacy C# (v1) | Native WinRT (v2) | Win32 GATT (v3) | **Win32 Kernel HID++ (v4)** |
| --- | ---: | ---: | ---: | ---: |
| Private committed memory | 31.76 MiB | 3.11 MiB | ~1.40 MiB | **~1.55 MiB** |
| Working set (fresh start) | 46.09 MiB | 17.35 MiB | ~8.05 MiB | **~8.60 MiB** |
| Loaded DLLs | — | 41 | 30 | **27** |
| Open handles | 525 | 216 | ~150 | **~151** |
| Cold / Easy-Switch / Lid re-arm | — | 1–3 s | ~200–1100 ms | **297 ms / 172 ms / 125 ms** |
| Executable size | — | 565 KB | ~495 KB | **472 KB** |

## Build

Requires Windows x64, MSVC (Visual Studio 2022 Build Tools), Windows SDK, and CMake 3.21+:

```powershell
cmake -S . -B build -A x64 -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Technical details in Brazilian Portuguese: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
Protocol and API references: [Logitech HID++ 2.0](https://github.com/Logitech/cpg-docs/blob/master/hidpp20/README.rst), [feature 0x1B04](https://lekensteyn.nl/files/logitech/x1b04_specialkeysmsebuttons.html), [Microsoft Bluetooth LE](https://learn.microsoft.com/en-us/windows/win32/api/bluetoothleapis/).
