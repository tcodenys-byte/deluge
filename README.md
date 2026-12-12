# deluge — by byte

A full-screen Windows desktop app that boots real Synthstrom Deluge firmware
(`.bin` / `.elf`) and lets you play it with mouse and keyboard. It keeps the
Deluge's panel layout and draws it in a calm palette: a warm-grey brushed panel,
charcoal keys with orange LED bars, an amber OLED, and muted pad colours.

## How it works

| Part | What it does |
| --- | --- |
| **Emulation core** | [delugemu](https://github.com/SynthstromAudible/delugemu): a QEMU machine model of the Deluge (RZ/A1L Cortex-A9, PIC pad/button controller, OLED, SSI audio, SD card). It runs the firmware unmodified. |
| **deluge.exe** (this repo) | Starts the core hidden. Reads the live hardware state (OLED pixels, pad RGB, button LEDs, gold-knob meters, volume) over a local VNC link. Draws its own panel and sends your mouse and keyboard input back. |
| **Audio** | Goes from the core to your Windows default output device (SDL/WASAPI, with DirectSound as fallback). |
| **SD card** | A normal folder (`sdcard_rw` by default). Each session copies it into a FAT32 image. At power-off, changes are written back to the folder. |

## Quick start (Windows 10/11, x64)

1. Download the `deluge-windows-x64` package: either the build artifact from the
   **Actions** tab or a release zip. Then extract it.
2. Put a firmware `.bin` in `firmware\`, or drag one onto the window.
3. Run `deluge.exe`. It opens full screen and powers on.
4. Optional: choose **SETUP → GET FACTORY SD CARD** to download Synthstrom's
   factory presets, songs and samples into the SD folder.

Package layout:

```
deluge\
  deluge.exe
  assets\panel_black.png
  emulator\            delugemu Windows runtime (qemu-system-arm.exe + DLLs)
  firmware\            your .bin / .elf images
  sdcard_rw\           the SD card (created on first run)
  deluge.ini, logs\    created on first run
```

## Controls

| Action | Mouse | Keyboard |
| --- | --- | --- |
| Pads | Click; hold to keep pressed | `1`–`8` = audition column |
| Buttons | Click | Shown in orange under each key |
| Knobs | Wheel, or right-drag up/down. Click = push | Arrows, `[ ]`, `- =`, PgUp/PgDn, Home/End |
| Hold pad + turn knob | Hold the pad, move over the knob, scroll | — |
| Latch (multi-hold) | `Alt` + click; release `Alt` to let go | — |
| Volume | Wheel over **VOLUME** | — |
| Full screen / window | — | `F11` |
| Setup | **SETUP** | `Esc` |
| Quit | — | `Ctrl+Q` or `Alt+F4` |

The bottom bar has **<** and **>** to cycle firmware in `firmware\`,
**POWER**, **SD** (pick the SD folder), **LOAD** (pick a firmware file) and
**SETUP**.

### Setup options

| Option | What it does |
| --- | --- |
| Low latency audio | Smaller buffers. Pads respond faster, but audio may crackle. |
| Stable clock | Runs on a deterministic clock, so audio has no glitches. Under heavy load, playback slows down instead. |
| Power on at start | Boots the firmware as soon as deluge opens. |
| Save SD changes | Writes the card back to the folder at power-off. |
| Keyboard hints | Shows the orange shortcut labels under each control. |
| Natural pad colours | Switches the muted palette back to the firmware's original colours. |
| MIDI over UDP | Uses `MidiSpec` in `deluge.ini`; default `udp:127.0.0.1:1999`. |
| Audio output | `auto` (default) follows the Windows default output device: SDL/WASAPI first, then DirectSound, then silent. Or force `sdl` or `dsound`. |

## Building

Cross-compile on Linux with MinGW-w64:

```sh
sudo apt-get install mingw-w64
./build.sh                       # -> build/deluge.exe
```

On Windows, run the same script from MSYS2's MINGW64 shell, then package it:

```powershell
pwsh scripts/package.ps1 -Exe build\deluge.exe -Out dist
```

CI (`.github/workflows/build.yml`) builds the exe and assembles the package
with the current delugemu Windows runtime. It renders preview images of the
panel with `deluge.exe --selftest out.png 1920x1080` and uploads everything as
artifacts. Pushing a tag `v*` also publishes a release zip.

## Notes and limits

- Emulation speed depends on your CPU. Dense projects can exceed real time.
  If that happens, audio breaks up briefly; **Stable clock** trades that for
  slower playback.
- USB (MIDI/audio over the Deluge's USB port) is not connected to the host.
- Logs are in `logs\emulator.log`. **SETUP → OPEN LOG** opens the file.
- The emulation core (delugemu, QEMU) is GPL-2.0-or-later. Its license and
  source links are in `emulator\`. Deluge firmware is © Synthstrom Audible and
  the community firmware contributors. This project is independent and not
  affiliated with Synthstrom Audible.
