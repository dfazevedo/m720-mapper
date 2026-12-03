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

To stop and remove it cleanly:

```powershell
.\M720Mapper.exe --uninstall
```

(The optional PowerShell scripts in `scripts/` remain available as well.)

## Commands

```powershell
.\M720Mapper.exe             # Run hidden in background
.\M720Mapper.exe --install   # Install to %LOCALAPPDATA%\M720Mapper, enable startup, and start
.\M720Mapper.exe --uninstall # Stop, disable startup, and remove installed binary
.\M720Mapper.exe --status    # Check session status (0=active, 1=waiting, 3=stopped, 4=initializing, 2=error)
.\M720Mapper.exe --stop      # Restore button reporting and stop gracefully
.\M720Mapper.exe --run       # Run in foreground and echo logs
.\M720Mapper.exe --diagnose  # Read-only GATT characteristic check
.\M720Mapper.exe --probe     # Query HID++ version and button reporting state
.\M720Mapper.exe --listen 30 # Log already-diverted button presses (1-120s)
```

Logs are written to `%LOCALAPPDATA%\M720Mapper\Mapper.log` (1 MiB cap with `.1` rotation).

## How v3 works

- **Pure Win32 (zero WinRT, zero COM projections, zero SetupAPI, zero Shell32):** uses `cfgmgr32.dll` (`DevCreateObjectQuery`, `CM_Get_Device_Interface_ListW`, `CM_Register_Notification`), `BluetoothApis.dll`, `PowrProf.dll`, `User32.dll`, and `Advapi32.dll` with static CRT linking.
- **Fast Easy-Switch reconnect (~200 ms after BLE link):** caches GATT path, characteristic, CCCD descriptor, HID++ feature index (`0x1B04`), and baseline snapshot per device address; wakes immediately on first BLE mouse packet via on-demand Raw Input (unregistered at 0% CPU while armed); uses `BLUETOOTH_GATT_FLAG_WRITE_WITHOUT_RESPONSE` and adaptive retry backoff (`50 → 100 → 150 → 250 → 500 → 1000 ms`).
  - *Note on M720 hardware:* the M720's `0x1B04` divert flag is volatile in mouse RAM and clears on every Easy-Switch channel change, so a click sent during the ~200 ms BLE GATT re-arm window still triggers the mouse's factory default.
- **Modern Standby / S3 recovery:** subscribes to `PowerRegisterSuspendResumeNotification` and re-verifies/re-arms automatically after wake; transient Bluetooth/PnP errors never terminate the resident process.
- **Corporate-ready:** single standalone `.exe`, non-elevated user-level execution, scan-coded `SendInput` events (`MapVirtualKeyW`) for compatibility with RDP/VDI/terminals. Note that Windows UIPI still blocks synthetic keystrokes sent from a non-elevated process to elevated (Administrator) windows.

## Measured on Windows 11 x64

| Metric | Legacy C# (v1) | Native WinRT (v2) | **Pure Win32 (v3)** |
| --- | ---: | ---: | ---: |
| Private committed memory | 31.76 MiB | 3.11 MiB | **~1.40 MiB** |
| Working set (fresh start) | 46.09 MiB | 17.35 MiB | **~8.05 MiB** |
| Loaded DLLs | — | 41 | **25** |
| Open handles | 525 | 216 | **~143** |
| Executable size | — | 565 KB | **~495 KB** |

## Build

Requires Windows x64, MSVC (Visual Studio 2022 Build Tools), Windows SDK, and CMake 3.21+:

```powershell
cmake -S . -B build -A x64 -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Technical details in Brazilian Portuguese: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
Protocol and API references: [Logitech HID++ 2.0](https://github.com/Logitech/cpg-docs/blob/master/hidpp20/README.rst), [feature 0x1B04](https://lekensteyn.nl/files/logitech/x1b04_specialkeysmsebuttons.html), [Microsoft Bluetooth LE](https://learn.microsoft.com/en-us/windows/win32/api/bluetoothleapis/).
