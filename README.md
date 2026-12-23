# RetroFW 2.3+ (RS-97 Plus)

> **Work in Progress:** RetroFW 2.3+ and its accompanying USB Dock Suite, CDC-NCM composite USB gadget, Vivante GC200 2D GPU driver, and 330 MHz JZ4760B AUX coprocessor stack are under active development. Features, APIs, and binaries are actively evolving.

A modernized, faster, drop-in upgrade to RetroFW 2.3 built for **Ingenic JZ4760B** RS-97 handhelds — verified on **RS-97 Plus** (`hwvariant=5b`, `Y030XX067A` 320×480 IPS, `CL3` & `CL6` DDR2) and also packaged for **RS-97 V3.0 `LKWY030A01`** (`hwvariant=3b`, `CL6`).

Your existing RetroFW 2.3 games, emulators, saves, and OPKs continue to work out of the box — while the whole handheld feels noticeably faster, cleaner, and far more capable.

---

## Features & Enhancements

### System, Power & Performance
- **Faster Boot & Shutdown:** Trimmed startup delays and sped up SD card detection so the handheld boots into the menu in ~3.5 seconds (down from over 5 seconds) and powers down cleanly.
- **True Pitch-Black Sleep Mode:** Standby now fully shuts off the screen backlight instead of leaving a dim gray glow, extending battery life and waking cleanly on any button press—even at the lowest brightness setting (`1`).
- **Battery-Friendly Menus & Smooth Clock Scaling:** Menus default to a cool 420 MHz to conserve battery, while games scale smoothly to your chosen clock speed with steady 60 Hz display timing (typically stable up to ~660–678 MHz depending on the individual handheld, with extra headroom available in settings).
- **System-Wide Graphics & Audio Acceleration:** Unlocked the handheld's built-in hardware accelerator (MXU) in both the kernel and the core SDL 1.2 library, giving existing games and emulators faster screen drawing (`4.7×` fills) and audio mixing (`2.3×`) automatically.
- **Smarter Memory Management:** Prioritizes fast compressed RAM (`ramzswap0`) before touching SD-card swap, keeping memory-heavy games and ports responsive instead of stuttering or crashing.
- **Drop-In Compatibility:** Existing RetroFW 2.3 games, saves, and OPK apps continue to work out of the box, with both a fresh flashable SD image (auto-expanding on first boot) and a non-destructive in-place upgrade.

### Hardware Dual-OSD OS Layer (`os-layer/`)
- **Quick Access Menu (`rs97-qamd` + `/dev/jz_osd0`):** Press the physical **Brightness** button inside any running game or app to open a hardware-composited `320×480` `FG0` drop-down overlay with `EVIOCGRAB` input isolation — controlling **Brightness** (with clean 1-tap wake from 0% screen-off), **Night Tint** warm amber blue-light filter (`0–100%`), **live `FG0` Perf HUD** (`Off / FPS / Full` with CPU%, AUX%, GPU%, RAM, MHz, Battery), **CPU Clock (`420..816 MHz`)**, **live IPU Scaling**, **0% CPU Hardware IPU Filter (`SMOOTH / CRISP / SHARP`)**, **0% CPU `FG0` Overlays (`CRT LIGHT / STRONG / GRILLE`, `GBC LCD`, `GBA LCD`)**, **Slot `0..8` + `AUTO (9)` Save/Load State** with live floating RGB565 thumbnail preview cards, BMP Screenshots, and **Save Snapshot & Power Off** (with boot-time **Instant Resume** and boot-ID-guarded `PlayStats`).
- **Non-Intrusive Corner Toasts (`rs97-toast`):** System notifications via `/tmp/rs97_toast.sock` rendered directly on hardware `FG0`.

### GMenuNX+ Launcher & Apps
- **Modern Refreshed Interface:** Ships with an updated **GMenuNX+ Modern** launcher featuring 4 clean minimalist themes (**MidnightMinimal** by default, plus **Amber**, **Crimson**, and **Emerald**), sharper fonts, and smoother navigation.
- **Recents, Instant Search & Play Time Tracking:** Jump right back into recently played games, filter large ROM libraries instantly with a rewritten search index, and keep track of how long you've spent in each title.
- **Built-In Performance Overlay:** Toggle a live on-screen performance HUD for any game or app straight from the `SELECT` menu.
- **Polished Controls & Stability:** Fixed double-skipping when tapping menu/tab buttons, patched a menu memory leak, and fixed a hang when booting with a USB cable connected.
- **On-Device Terminal App:** Includes a lightweight `st` terminal pre-installed on first boot for quick troubleshooting and tinkering right on the handheld.

### Connectivity, USB Dock Suite (WIP) & Modern Game Port Support
- **Plug-and-Play USB Networking (`CDC-NCM 1.0` + `RS97-DOCK` Virtual Drive):** Replaced legacy unsigned RNDIS drivers with a custom single-configuration USB-IF **CDC-NCM 1.0** + Read-Only USB Mass Storage composite gadget (`1d6b:0108`). Windows 10/11 (x64 & ARM64) binds Microsoft's inbox `usbncm.sys` + `USBSTOR.SYS` and Linux binds `cdc_ncm` + `usb-storage` automatically with zero driver installation, exposing a read-only `RS97-DOCK` drive containing the ready-to-run Windows (`rs97-dock.exe`) and Linux (`RS97-Dock-Linux.sh`) companions. Also includes Dropbear SSH/SCP alongside Telnet and FTP, plus a udev rule (`98-usb0-up.rules`) fixing Storage↔Charger USB network re-initialization.
- **60 FPS USB Video Out + System-Wide USB Audio Out (`usb-dock/`):** Play handheld games on a laptop/desktop monitor over USB with near-zero main CPU overhead (~0% Core 0 CPU via 330 MHz AUX + `DMAGP1` hardware capture/diff/compression, lossless `ENC_DIRTY_PAL8_RLE`) and live system-wide PCM audio tapped directly from the JZ4760B DMAC/AIC/DLV hardware, complete with 1-click handheld speaker mute, CRT scanlines, scaling/aspect controls, and screenshots.
- **Built-In Web Portal & Dual-Pane File Commander:** Access the handheld at `http://169.254.1.1` or use the native Windows/Linux tray dock featuring a Dual-Pane File Commander (pane-to-pane & OS drag-and-drop, clickable `Name`/`Size`/`Modified` sorting, recursive folder transfer, 1-click `.tar.gz` save backups), live telemetry, and built-in Root & Pocket AI terminals.
- **Vivante GC200 2D GPU & 330 MHz JZ4760B AUX Coprocessor:** Ships with `gc200.ko` and `jz_aux.ko` auto-loaded at boot, unlocking hardware-accelerated 2D blits/filters and dual-core AUX compute (used by the USB Dock video engine, PCSX4All+, PocketSNES+, EasyRPG+, E-Reader+ Kokoro Nano TTS, and Pocket AI).
- **Complete, Working SDL2 Support:** Replaced RetroFW 2.3's unfinished dummy SDL2 library with a full native **SDL 2.30.11** video, input, and audio driver with hardware scaling up to `800×600`—unlocking modern indie ports and game decompilations (EasyRPG, Cataclysm, OpenLara, modern `fheroes2`, 2D decomps, and more) without needing to backport them to SDL 1.2.

### Optimized SNES & PlayStation Emulators
- **PocketSNES+ (Super Nintendo):** Major performance upgrades to tile rendering, zero-LUT transparency blending, cache-friendly screen clearing, MXU audio mixing, and special-chip (SA-1) handling—bringing demanding classics like *Donkey Kong Country 2*, *Kirby Super Star*, and *Super Mario RPG* up to much smoother, more playable speeds, alongside smoother frameskip options.
- **PCSX4All+ (PlayStation):** Extensive 3D geometry, texture/lighting, MXU audio, and memory optimizations that deliver major frame rate gains across the PS1 library, plus compressed **`.chd`** disc support, hitch-free background CD loading, fixed save states, and a refreshed MidnightMinimal UI.

---

## Downloads & Installation

Grab the latest release files from the [**Releases**](https://github.com/madcatsowega/retrofw-2.3-plus/releases) page:

### Option 1 — Fresh MicroSD Card (`.img.xz`)
Pick the image matching your handheld's LCD panel and DDR2 timing:
- **`RetroFW-2.3+-RS97Plus.img.xz`** — RS-97 Plus (`Y030XX067A` IPS, `hwvariant=5b`, standard `CL3` DDR2).
- **`RetroFW-2.3+-RS97Plus-CL6.img.xz`** — RS-97 Plus / late RS-97 V3.0 with `Y030XX067A` IPS and relaxed **`CL6` DDR2** (use this if your unit came with factory `CL6` RAM or fails to boot on `CL3`).
- **`RetroFW-2.3+-RS97V3-LKWY030A01-CL6.img.xz`** — RS-97 V3.0 with the `LKWY030A01` 320×480 panel (`hwvariant=3b`, `CL6` DDR2).

1. Download the matching `.img.xz` (and verify against `SHA256SUMS.txt`).
2. Burn it to a microSD card using **BalenaEtcher**, **Raspberry Pi Imager**, **Rufus**, or on Linux:
   ```bash
   xzcat RetroFW-2.3+-RS97Plus-CL6.img.xz | sudo dd of=/dev/sdX bs=4M status=progress conv=fsync
   ```
3. Insert the card into the internal SD slot and power on. On first boot, it automatically sets up the swap partition, expands the `RETROFW` FAT32 data partition across the rest of your SD card, reboots once, and opens straight into **`GMenuNX+ Modern` (`MidnightMinimal`)**.

> **Note:** The U-Boot boot splash logo intentionally remains the classic RetroFW `2.3` artwork — that's normal and why this release is named **RetroFW 2.3+**.

### Option 2 — In-Place Upgrade (`-Upgrade.zip`)
Already have RetroFW 2.3 set up with all your ROMs and saves? Download the matching `-Upgrade.zip` (`RetroFW-2.3+-RS97Plus-Upgrade.zip` or `RetroFW-2.3+-RS97V3-LKWY030A01-Upgrade.zip`) and follow `UPGRADE.txt` inside to update just `uImage` + `rootfs.squashfs` without wiping your data partition.

---

## Technical Details

- **Kernel (`RetroFW Kernel+ #17`)** — [`madcatsowega/retrofw-kernel-plus`](https://github.com/madcatsowega/retrofw-kernel-plus):
  - **`/dev/jz_osd0` Hardware Dual-OSD (`FG0`) + QAM Key Handoff (`/proc/jz/backlight_key`, `/proc/jz/power_key`):** Native `320×480` RGB565 uncached overlay mmap with color-key, global alpha, hardware `fb_flip_count` FPS counter, and automatic failsafe restore on close (with >4s emergency hard poweroff always intact in kernel).
  - **0% CPU Hardware IPU Filter (`/proc/jz/ipu_filter`):** Live `0=Smooth (Bilinear)`, `1=Crisp (Sharp-Bilinear)`, `2=Sharp (Nearest)` LUT tuning directly inside JZ4760B IPU hardware.
  - ABI-compatible JZ4760B MXU SIMD register context-switch (`0/400` errors on stress test; 100% compatible with stock `.ko` modules).
  - LZO `/dev/ramzswap0` (48 MiB, priority 100) ahead of SD swap.
  - I-cache-locked (`Fill_I`) atomic `/proc/jz/clock` (`240–816 MHz` configurable; typical silicon stability ~660–678 MHz) with 60 Hz LCD `LPCDR` + `DDRC` sync, dual-tier `1:3:6:6` OC mode, and independent PLL1 27.000 MHz TVE clock.
  - Composite USB-IF **CDC-NCM 1.0 (`f_ncm.c`) + Read-Only USB Mass Storage (`f_ro_msc.c`, `RS97-DOCK`)** single-configuration gadget (`1d6b:0108`, `bcdDevice 7.16`) sustaining `>3 MB/s` over USB without unsigned Windows drivers.
  - True PWM-off `backlight=0` on `Y030XX067A` with automatic 2 ms 20% LED boost-IC wake kick; physical brightness button steps `1 → 5 → 10..100 → 1`.
  - `HZ=250`, `PREEMPT_VOLUNTARY`, `!SLUB_DEBUG`, `noop` I/O scheduler, SquashFS fragment cache `8`, quiet UART boot (`DEFAULT_CONSOLE_LOGLEVEL=4`).
- **USB Dock Suite (`usb-dock/`, WIP)**:
  - `rs97_streamd`: unified device daemon (`:9700` video, `:9702` hardware DMAC Ch6 PCM audio tap, `:80` Web Dock HTTP/API; `:9701` reserved for Pocket AI) with 330 MHz AUX + `DMAGP1` coprocessor firmware (`aux/stream_aux_fw.c`).
  - `host/rs97_dock.py` (Linux PyQt5 tray dock + Dual-Pane File Commander + `paplay`/`aplay` audio) and `host/rs97_dock_win.c` + `rs97_win_http.h` + `rs97_win_commander.h` (zero-dependency native Win32 dark-mode dock + `waveOut` audio + Dual-Pane File Commander + built-in VT100 terminals).
  - `device/build_dock_img.py`: builds the read-only `2.5 MB` MBR+FAT16 `rs97_dock.img` virtual drive staged in tmpfs on boot.
- **Native `SDL 2.30.11` (`libSDL2-2.0.so.0.3000.11`)**:
  - Custom `retrofw` `/dev/fb0` driver (`sdl2-retrofw/`) with hardware IPU scaling up to `800×600` RGB565, triple-buffered `FBIOPAN_DISPLAY` tear-free VSync (verified **63.6 FPS** on hardware), cached RAM shadow framebuffer, zero-udev `/dev/input/event*` `evdev` scanner, OSS `/dev/dsp` audio, and automatic software-renderer fallback for `SDL_RENDERER_ACCELERATED`.
  - 100% ABI drop-in (`SONAME: libSDL2-2.0.so.0`) for stock `SDL2_image`, `SDL2_ttf`, `SDL2_mixer`, `SDL2_gfx`, and `SDL2_net`.
- **MXU-Accelerated `SDL 1.2` (`libSDL-1.2.so.0.11.4`)**:
  - Built from `SDL 1.2.15` + all 16 official RetroFW 2.3 patches + hardware-verified (`0/N` CRC-32 diffs) JZ4760B SIMD/cache kernels (`FillRect 4.66×`, `MixAudio 2.29×`, `BlitCopy 1.13×`, `BlitARGB565 1.03×`).
- **Cold-Boot Pipeline (`5.14s → 3.45s`)**:
  - Trimmed `S10udev` + direct `busybox blkid` FAT-first `S60udev` (`0.25s`, mounts `/media/RETROFW` synchronously before GMenuNX+ and defers slow `ext3` journals to the background) + async `S05retrofw-plus`.
- **Userspace Stack**:
  - `GMenuNX+ Modern` ([`madcatsowega/gmenunx-plus`](https://github.com/madcatsowega/gmenunx-plus)) baked into `/usr/bin/gmenunx`, `libperfhud.so`, Dropbear `2025.87` SSH/SCP via `inetd`, and `st` Terminal (`st.opk` seeded non-destructively on first boot).

---

## Companion `+` Projects
- **Kernel+**: [`madcatsowega/retrofw-kernel-plus`](https://github.com/madcatsowega/retrofw-kernel-plus)
- **Launcher**: [`madcatsowega/gmenunx-plus`](https://github.com/madcatsowega/gmenunx-plus)
- **PlayStation**: [`madcatsowega/pcsx4all-plus`](https://github.com/madcatsowega/pcsx4all-plus) (`PCSX4All+` — MidnightMinimal UI, MonoCLUT/LitCLUT GPU, MIPS32 MADD GTE, MXU SPU, CHD + AsyncCD)
- **SNES**: [`madcatsowega/pocketsnes-plus`](https://github.com/madcatsowega/pocketsnes-plus) (`PocketSNES+` — zero-LUT SWAR color math, occlusion-skip `DrawTile16`, direct BW-RAM & SA-1 shutdown, `pref 30` clears, MXU echo/FIR)

---

## Hardware Compatibility
- Built and silicon-verified on **RS-97 Plus** (`hwvariant=5b`, `Y030XX067A` 320×480 IPS panel, 128 MB RAM, Ingenic JZ4760B) with both **`CL3`** and **`CL6`** bootloaders.
- Also packaged for **RS-97 V3.0 `LKWY030A01`** (`hwvariant=3b`, `320×480`, 128 MB RAM, JZ4760B, `CL6` bootloader) — built from the same Kernel+ #17 tree with `LCD=LKWY030A01 GPIO=RETROGAME` (please test on a spare/backed-up SD card first).
- **Do not** flash a `Y030XX067A` image onto an `LKWY030A01` panel (or vice versa) — mismatched panel drivers result in a black screen.

---

## About This Project

This is a personal hobby project built for my own RS-97 Plus using AI-assisted workflows, with all features and builds tested on real hardware. I'm sharing it as-is in case others find it useful, but I'm not accepting pull requests or providing ongoing support / issue triage. Feel free to fork the repository and adapt it however you like!
