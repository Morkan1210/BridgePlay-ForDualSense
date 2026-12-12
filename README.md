# BridgePlay-ForDualSense

**English** | **[한국어 (Korean)](README.ko.md)**

Universal **Wired (USB-C)** and **Wireless (Bluetooth)** Sony DualSense (`054C:0CE6`) & DualSense Edge (`054C:0DF2`) runtime for Windows games running on macOS via **Bridgeplay / CrossOver / Wine**.

Brings **100% 3 kHz Voice-Coil HD Haptics**, **Built-in Controller Speaker**, **Adaptive Triggers**, and **Zero-Restart USB ↔ Bluetooth Hot-Swap** to PlayStation PC SDK (`libScePad`) and native Raw HID / WASAPI / SDL Windows games on Apple Silicon Macs — **with zero kernel extensions, zero Bluetooth L2CAP hacks, and 100% native controller input**.

---

## Feature Matrix

| Feature | Wired (USB-C) | Wireless (Bluetooth) |
| --- | --- | --- |
| **3 kHz Voice-Coil HD Haptics** | 100% Native 4ch 48 kHz Direct | **100% Full 3 kHz Stereo (`0xD2` 2×64B)** |
| **Built-in Controller Speaker** | 100% Native 4ch 48 kHz Direct | **100% Simultaneous (`0x33` 24 kbps Hybrid Fullband Mono) / `0x32` 48 kbps Speaker-Only** |
| **Adaptive Triggers (L2 / R2)** | 100% (`1000 Hz` USB `0x02`) | **100% (`0x31` instant event + sparse dedup)** |
| **USB ↔ Bluetooth Hot-Swap** | Seamless zero-restart handoff | Seamless zero-restart handoff |
| **3.5mm Headset Jack & Battery** | Auto-detected | Auto-detected (Feature Report `0x05` unlock) |
| **Optional Mac / AirPods Routing** | — | Optional `auto` / `mac_audio` mode + live macOS Default Output switching |

---

## How Wireless Simultaneous Speaker + HD Haptics Works on macOS

On macOS, `IOBluetoothHIDDriver` caps Bluetooth HID output reports in Active Mode at **`~10–11 KB/s`** (preventing Sony's native 547B `0x39` report at `25.6 KB/s`), while opening raw L2CAP `PSM 0x0013` disrupts native macOS HID input.

Through empirical live in-game benchmarking (`bpds probe-active` & `bpds probe-opus`), BridgePlay-ForDualSense v1.0.1 solves this cleanly within macOS's native `IOHIDDeviceSetReport` API:

| BT Report Format (Live Active Mode) | Payload Composition | Measured Rate | Wire Bandwidth | Avg Write Latency |
| --- | --- | --- | --- | --- |
| `0x32` (142B Sync @ 46.9 Hz) | Speaker-Only (`48k`) or Haptics-Only (`100%`) | `46.8 / 46.9 Hz` | `6.49 KB/s` | `0.47 ms` |
| **`0x33` (206B Sync @ 46.9 Hz)** | **`100% 0xD2 (2×64B)` + `100% 0xD3 (2×30B)`** | **`46.5 / 46.9 Hz`** | **`9.36 KB/s`** | **`1.30–3.09 ms`** |
| `0x34` (270B Sync @ 46.9 Hz) | `100% 0xD2` + `48k 0xD3` | `34.5 / 46.9 Hz` | `9.09 KB/s` *(capped)* | `23.24 ms` |
| `0x39` (547B Sync @ 46.9 Hz) | PS5 Native `160k` + `0xD2` | `18.6 / 46.9 Hz` | `9.95 KB/s` *(capped)* | `46.47 ms` |

Key engineering details verified on real hardware:
- **Exact `206/206B` Packing in `0x33`**: `Header (2B) + 0x91 (8B) + 0xD2 Haptics (130B) + 0xD3 Speaker (62B) + CRC32 (4B) = 206B` (`9.66 KB/s`), sitting right inside macOS Active-Mode's `~10 KB/s` ceiling.
- **DualSense Firmware Opus Hybrid Fullband (`TOC=0x70/0xF0`, Hard CBR `VBR=0`)**: Confirmed DualSense firmware contains a standard `libopus` decoder supporting **Opus Hybrid Fullband 10 ms Mono** (`0–8 kHz` SILK for smooth lows/mids + `8–20 kHz` CELT for crisp highs/SFX). Using **Hard CBR (`VBR=0`)** guarantees `100%` exact `30B/60B` frames (`short=0`, avoiding CELT backwards tail-bit corruption from zero-padding) and `0` RFC 6716 Code-3 (`c=3`) clicks.
- **Zero-Drop Micro-Catch-Up Pacing**: 4-tap Catmull-Rom cubic resampler (`48 kHz → 45 kHz`), `0.92` linear soft-limiter knee, `106.7 ms` ring cap with inaudible `19.5 ms` catch-up pacing above `64 ms`, and a `450 ms` `0x32` congestion relief guard (`spkDrops = 0`, `spkUnder = 0` across 5,450+ live packets).
- **Universal Win64 Hooks**: Non-conflicting `hid.dll` + `mmdevapi.dll` + `bpds_core.dll` proxies (works alongside `version.dll`/`dinput8.dll` mod loaders) with COM `CoCreateInstance(Ex)` IAT hooks and 6-export x86_64 inline detours on `libScePad.dll`.

---

## Prerequisites

- **macOS** on Apple Silicon (tested on macOS with CrossOver / Bridgeplay Wine + D3DMetal)
- **Xcode Command Line Tools** & **Homebrew** dependencies:

```bash
xcode-select --install
brew install opus pkg-config mingw-w64
```

---

## Quick Start

### 1. Build
```bash
git clone https://github.com/Morkan1210/BridgePlay-ForDualSense.git
cd BridgePlay-ForDualSense
./build.sh
```

### 2. Install & Start the macOS Background Daemon
```bash
./build/macos/bpds install-daemon
~/bin/bpds status
```
*(Symlinks `bpds` into `~/bin/bpds` and `/usr/local/bin/bpds` if writable, and starts the `com.bridgeplay.dualsense` LaunchAgent.)*

**Upgrading:** after pulling new code, run `./build.sh` and then `./build/macos/bpds install-daemon` again. It is safe to re-run: it checks the new daemon binary exists, stops the old daemon and waits for it to exit, starts the new one, and prints `Upgraded daemon (PID old -> new)` once the new process answers. Your `config.json` (including saved profiles) is not touched. `bpds status` shows a `Build:` line so you can see which build is running.

### 3. Install into a Game
- **Bridgeplay / Steam AppID**:
  ```bash
  bpds install <steam-appid>
  # or by game executable directory:
  bpds install "/path/to/Game"
  ```
- **CrossOver / Whisky / Heroic / Plain Wine**:
  1. Run `bpds install "/path/to/Game"` (places `bpds_core.dll`, `hid.dll`, and `mmdevapi.dll` next to the game `.exe`, backing up any existing files as `*.bpds.bak`).
  2. Set Wine DLL overrides in your bottle/launcher environment:
     ```text
     WINEDLLOVERRIDES="hid=n,b;mmdevapi=n,b"
     ```

---

## Configuration & CLI Commands

Live configuration is stored at `~/.config/bridgeplay-dualsense/config.json` and hot-reloaded without restarting games:

```bash
bpds status                                # Controller, USB/BT transport, battery, jack & live latency
bpds config                                # Show current config
bpds config speaker_preamp 4               # DualSense BT/USB speaker gain (0..7, default: 4)
bpds config bt_speaker_mode bt_experimental # Default: 0x33 100% HD haptics + built-in speaker
bpds config bt_speaker_mode auto           # Alternative: route BT controller speaker cleanly to Mac/AirPods
bpds config speaker_output_device "AirPods" # Dedicated CoreAudio device for auto/mac_audio mode (or "default")
bpds config usb_audio_mode direct          # Zero-hop USB 4ch passthrough ("direct" or "daemon")
bpds audio-devices                         # List available macOS CoreAudio output devices
bpds probe-active                          # Live in-game Active-Mode 0x32/33/34/36/39 throughput benchmark (about 20-30 s; each stage is capped at 2.5 s)
bpds probe-opus                            # Isolated 0x32 24 kbps Opus codec listening probe
bpds test-speaker / test-haptics / test-triggers
bpds log on [--cat all|usb,bt,audio,hid,triggers,wasapi,scepad,ipc]
bpds log off                               # Detailed daily logging (OFF by default)
```

---

## Menu-bar app (optional)

A small SwiftUI menu-bar app shows the controller, transport, battery and current haptics/trigger settings, and offers the `test-*` actions. If your daemon has `bpds profile` support it also lists profiles for one-click switching. It only talks to the running daemon over its control socket, so it needs nothing beyond the Xcode Command Line Tools.

```bash
./app/build-app.sh                       # builds build/app/BridgePlayMenu.app and runs its parser tests
open build/app/BridgePlayMenu.app
build/app/BridgePlayMenu.app/Contents/MacOS/BridgePlayMenu --dump-status   # headless check
```

The app is ad-hoc signed and unnotarized, so build it locally rather than downloading it. It hides the Dock icon (`LSUIElement`); quit it from its own menu.

**Start at Login:** run `./app/build-app.sh --install` to copy the app to `~/Applications/BridgePlay Menu.app` (a stable location; the build folder is wiped on every rebuild), then tick **Start at Login** in its menu. macOS lists it under System Settings > Login Items, where you can also turn it off, and may ask you to approve it once. Re-running `--install` after a rebuild keeps the setting. `BridgePlayMenu --login-item status|enable|disable` does the same from a terminal.

## Clean Uninstall

```bash
bpds uninstall "/path/to/Game"   # Removes proxy DLLs and restores any *.bpds.bak backups
bpds uninstall-daemon            # Stops & removes com.bridgeplay.dualsense LaunchAgent and CLI symlinks
```

---

## Important Notes & Disclaimer

- **Single-Player / Offline Games Only**: Because this project places proxy DLLs (`hid.dll`, `mmdevapi.dll`) in the game directory, **do NOT install it into online multiplayer games with anti-cheat systems** (EAC, BattlEye, Vanguard, Ricochet, etc.).
- **Bluetooth Active Mode**: macOS puts idle DualSense controllers into Bluetooth Sniff Mode (`~35 Hz`). Full `46.875 Hz` `0x33` throughput activates automatically as soon as the controller is actively used in-game. When simultaneously streaming A2DP audio over Bluetooth headphones (e.g. AirPods), BT radio sharing may occasionally trigger the built-in `0x32` congestion guard (or use `bpds config bt_speaker_mode auto` to mix controller audio directly into your AirPods!).
- **Clean-Room Open Source**: Contains zero Sony firmware, SDK binaries, or game assets. Unofficial community project — **not affiliated with or endorsed by Sony Interactive Entertainment, Apple, CodeWeavers, or Bridgeplay**. DualSense is a registered trademark of Sony Interactive Entertainment Inc.

## Acknowledgments & Protocol References

Special thanks to the open-source hardware reverse-engineering community whose public documentation of DualSense USB/Bluetooth HID report formats made interoperability possible:

- [awalol/DS5Dongle](https://github.com/awalol/DS5Dongle) & [loteran/DS5Dongle](https://github.com/loteran/DS5Dongle) — DualSense Bluetooth audio & haptics report structure documentation
- [XephyLon/dualsense-bt-haptics](https://github.com/XephyLon/dualsense-bt-haptics) — Bluetooth audio protocol research (`0x32`/`0x33`/`0x34` report family)
- [yyusvf/ds5-bt-haptics](https://github.com/yyusvf/ds5-bt-haptics) — Bluetooth 3 kHz haptics & control TLV documentation
- [GeorgLegato/LinuxAudio4Dualsense5](https://github.com/GeorgLegato/LinuxAudio4Dualsense5) — DualSense audio routing & preamp bit documentation
- [boykopovar/AnyPS5](https://github.com/boykopovar/AnyPS5) — DualSense HID report research

*No source code was copied from any of the projects above; BridgePlay-ForDualSense is an independent clean-room implementation referencing publicly documented DualSense HID report layouts and constants strictly for hardware interoperability.*

## License

[MIT License](LICENSE)
