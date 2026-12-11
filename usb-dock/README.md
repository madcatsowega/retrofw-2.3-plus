# RS-97 Plus USB Dock Suite (Work in Progress)

> **Work in Progress:** Part of the **RetroFW 2.3+** firmware modernization for the RS-97 Plus (`JZ4760B`). Features, protocols, and UI are actively evolving.

Turns a single USB cable into a **driverless Windows 10/11 (x64 & ARM64) + Linux + macOS USB network, 60 FPS big-screen video/audio dock, Dual-Pane File Commander, and terminal suite** while preserving GMenuNX+'s `Charger` / `Storage` popup.

## Components

1. **Composite `g_ether.ko` (`CDC-NCM 1.0` + Read-Only `RS97-DOCK`)** (in `madcatsowega/retrofw-kernel-plus`):
   - Single-configuration USB-IF **CDC-NCM 1.0** (`f_ncm.c`, `NTB16 4096 B`, `wNdpDivisor=4`, zero-ZLP 4-byte NTB pad) + **Read-Only USB Mass Storage** (`f_ro_msc.c`, `RS97-DOCK`) under `VID:PID = 1d6b:0108`, `bcdDevice = 7.16`.
   - Auto-binds Microsoft's inbox **`usbncm.sys` + `USBSTOR.SYS`** on Windows 10/11 (x64 & ARM64) and **`cdc_ncm` + `usb-storage`** on Linux with **zero unsigned drivers** (`>3.0 MB/s` sustained, `0` errors).
   - Exposes a read-only `2.5 MB` MBR+FAT16 virtual drive (`/tmp/rs97_dock.img`, built by `device/build_dock_img.py`) containing `rs97-dock.exe`, `RS97-Dock-Linux.sh`, and `Open-RS97-Web-Portal.html` alongside USB networking (`169.254.1.1`).

2. **Handheld Daemon (`device/rs97_streamd.c` + `device/aux/stream_aux_fw.c`)**:
   - **`:9700` 60 FPS USB Video Out:** Offloads framebuffer/IPU capture, dirty-rect diffing, and lossless `ENC_DIRTY_PAL8_RLE` compression to the **330 MHz JZ4760B AUX core + `DMAGP1`** (`~0%` Core 0 CPU, yieldable `O_NONBLOCK` AUX owner so games/emulators preempt instantaneously).
   - **`:9702` System-Wide USB Audio Out:** Hardware DMAC Channel 6 + AIC + DLV live PCM tap (`AUDIO_MAGIC 0x41373952`, leaves `:9701` free for Pocket AI) with 1-click `/dev/mixer` handheld speaker mute (auto-unmutes on disconnect).
   - **`:80` Built-In Web Portal (`http://169.254.1.1`):** Live video + Web Audio out, file browser & 1-click `.tar.gz` save backups, live telemetry, and companion downloads.

3. **Desktop Tray Companions (`host/`)**:
   - **Linux (`host/rs97_dock.py` / `RS97-Dock-Linux.sh`):** PyQt5 tray dock with `paplay`/`aplay` audio, Video & Audio Controls Toolbar, HUD/CRT/Screenshot, Root & Pocket AI terminals, Start-on-Login toggle, and **Dual-Pane File Commander** (pane-to-pane & desktop drag-and-drop, clickable `Name`/`Size`/`Modified` sorting, recursive transfers).
   - **Windows 10/11 (`host/rs97_dock_win.c`, `rs97_win_http.h`, `rs97_win_commander.h` → `rs97-dock.exe`):** Zero-dependency native Win32 dark-mode dock with `waveOut` audio, Video & Audio Controls Toolbar, HUD/CRT/BMP Screenshot, built-in VT100 Root & Pocket AI terminals, self-installing Start-with-Windows (`%LOCALAPPDATA%\RS97Dock`), and **Dual-Pane File Commander** (pane-to-pane & Explorer drag-and-drop, clickable `Name`/`Size`/`Modified` sorting, recursive transfers).

## Viewer Hotkeys
- `F` / `F11` / Double-click: Toggle Fullscreen
- `B`: Toggle handheld LCD backlight OFF/ON (auto-restores on disconnect)
- `U`: Toggle USB Audio Out ON/OFF
- `M`: Mute/unmute handheld speaker
- `A`: Cycle aspect ratio (`4:3 Classic` / `Crisp Integer` / `Fill Window`)
- `C`: Toggle CRT scanlines
- `S`: Save screenshot
- `3` / `6`: Switch 30 FPS ↔ 60 FPS
- `H`: Toggle live FPS/bandwidth HUD
