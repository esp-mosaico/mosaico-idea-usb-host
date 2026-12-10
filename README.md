| Supported Targets | ESP32-S31 |
| ----------------- | --------- |

# ESP-Mosaico USB Host

* [中文版](./README_CN.md)

**ESP-Mosaico USB Host** is an ESP-IDF application and modular component suite for [ESP-Mosaico](https://github.com/esp-mosaico) (`ESP32-S31`). Connect a USB-C to USB-A OTG adapter (or a direct USB-C peripheral cable) to turn the board into a standalone USB Host workbench supporting keyboards, mice, HID/XInput gamepads, USB MIDI controllers, UVC cameras, UAC1 audio devices, FAT32 USB flash drives, and multi-tier USB hubs.

```text
USB Peripherals / Hubs
  -> usbh (HID / XInput / MIDI / UVC / UAC1 / MSC)
  -> app_cam / app_audio / app_lib / app_pics
  -> app_ui (480x480 RGB565) -> app_display (ESP-GSP / CO5300 OLED)
```

![ESP-Mosaico USB Host Overview](docs/images/en/cover-hero.png)

## Overview

When any supported peripheral is attached, the device identifies its class and displays a quick-launch card on the 480x480 OLED screen. Eighteen built-in mini-apps cover seven peripheral classes, alongside an offline media library and a live USB Bus Inspector.

Key engineering properties:

- **14 acyclic ESP-IDF components** under `components/` (`main/` is a thin composition root). All Tier 0 and Tier 1 components are C++-compatible (`extern "C"`), carry standalone `idf_component.yml` manifests, and have zero dependency on `app_ui`.
- **Hardware-accelerated imaging and resilient audio**: ESP32-S31 hardware JPEG decode/encode and PPA scaling for UVC cameras; 48 kHz ES8311 + UAC1 audio mixer with 8-voice polyphonic synthesis, YIN pitch detection, and 16 kHz Ogg Opus recording; 16 KiB chunked PSRAM streaming for hot-unplug-safe USB drive playback.
- **Non-destructive Vibe Mode coexistence**: Inherits Vibe Mode language, brightness, haptics, and Wi-Fi credentials read-only from `sysmeta`; isolates user data under `/nand/usb_host/`; never auto-formats `/nand` or USB drives.
- **Host RGB565 simulator and offline test suite**: The exact production C UI compiles natively on macOS and Linux for interactive browser preview and automated regression checks.

## Supported Peripherals and Built-in Apps

| Peripheral Class | Built-in Apps | Capabilities |
| --- | --- | --- |
| USB Keyboard | Typewriter, Key Piano, Notes | Distraction-free NAND note-taking (`Esc` saves and exits), 18-key letter piano with octave shift, global arrow-key navigation, and Wi-Fi password input |
| USB Mouse | Paint, Global Cursor | 5-color brush canvas (left draw, right erase, scroll wheel size, JPEG export to Gallery) and system-wide pointer/scroll |
| HID / XInput Gamepad | Comet, Pad Test | Full-screen asteroid dodger with collision motor rumble (also touch playable) and live button/stick/trigger/rumble diagnostics |
| UVC Camera | Camera, Mirror, Time-lapse, Gallery | Hardware-accelerated MJPEG and YUY2 live preview with FPS readout, full-screen mirror, 2/5/10/30/60 s interval capture, onboard photo viewer |
| USB MIDI | Synth | Class-compliant USB MIDI 1.0 8-voice synthesizer (Sine, Square, Saw, Triangle) to board speaker or USB headset |
| UAC1 Audio | Recorder, Monitor, Tuner, Playback | 16 kHz Ogg Opus recording, 48 kHz live mic-to-headset monitor, YIN 6-string guitar tuner (`E2`-`E4`), MP3/WAV/Opus playback |
| USB Drive (MSC) | Files, Copy to Drive | FAT/FAT32/exFAT browser with long filenames, photo and UTF-8 text viewer, hot-unplug-safe audio streaming, one-tap backup to `USB_HOST/` |
| Any Device / Hub | Inspector | Live VID:PID, manufacturer, bus speed, hub port topology, per-device and total 500 mA power budget, live raw HID/MIDI preview, explicit error reasons |

Without any peripheral attached, the offline **Library** (Gallery, Notes, Playback), touch **Key Piano**, touch **Comet**, and onboard-mic **Tuner** remain directly usable.

![Create and Capture](docs/images/en/cover-creative.png)

![Music and Audio Lab](docs/images/en/cover-audio-midi.png)

![Play and Storage Hub](docs/images/en/cover-play-storage.png)

![USB Bus Diagnostics and Backup](docs/images/en/cover-inspector.png)

### Peripheral Compatibility

| Peripheral Class | Support | Notes |
| --- | --- | --- |
| HID Keyboard / Mouse / Media / Knob | Supported | Full HID report descriptor parser with scroll and multi-key support |
| HID / XInput Gamepad | Supported | Normalized button/axis mapping and motor rumble feedback |
| USB MIDI Keyboard / Controller | Supported | Standard USB Audio/MIDI 1.0 class |
| UVC Webcam | Supported | Hardware MJPEG and YUY2; H.264-only cameras report a clear unsupported reason |
| UAC1 Mic / Headset / USB Audio | Supported | USB Audio 1.0; UAC2-only devices report a clear unsupported reason |
| USB Flash Drive / Card Reader (MSC) | Supported | FAT/FAT32/exFAT with long filenames; never auto-formats storage |
| USB Hub (including cascaded hubs) | Supported | Bus automatically runs at Full-speed because ESP32-S31 lacks a Split-Transaction (TT) engine |
| UAC2 Audio / USB Ethernet (NCM) | Not supported | Enumerated in Inspector with an explicit diagnostic reason |

## Hardware Required

- **ESP-Mosaico** development board (`esp32s31`, 16 MiB Flash, no expansion board required)
- **USB-C to USB-A OTG adapter** or direct USB-C peripheral cable
- Optional: externally powered **USB Hub** when connecting multiple peripherals or devices requesting more than **500 mA**

### Returning to Vibe Mode

While USB Host is running, the onboard USB-C port operates in **USB Host mode** and will not enumerate as a serial or ESP-Iris device on a PC. Return to Vibe Mode using either method:

1. **In-App Switch (Recommended)**: Open **Settings -> Vibe Mode -> OK** from the top-right corner of the home screen.
2. **Hardware Fallback**: Power off or reset the board, then **hold the AI button while powering on**.

## How to Use

### Prerequisites

Firmware builds require two read-only upstream checkouts (details in [Build, Flash, and Test Guide](docs/build.md)):

1. **Pinned ESP-IDF** (`master` at commit `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe`) with `esp32s31` tools installed.
2. **ESP-Mosaico Vibe** checkout (`ESP_MOSAICO_VIBE`) with initialized submodules (`esp-mosaico-bsp` and `esp-mosaico-utils`).

### Build and Flash

```sh
source "$IDF_PATH/export.sh"
export ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe

idf.py set-target esp32s31
idf.py build
```

Or use the build helper (set `APP_IRIS_PYTHON` to also generate `build/usb_host-system-update.irisfw`):

```sh
bash tools/build.sh
```

Install onto ESP-Mosaico via **Vibe Mode** (recommended):

```sh
python3 "$ESP_MOSAICO_VIBE/submodule/esp-mosaico-utils/mosaico-tools/mosaico.py" \
  --workspace "$ESP_MOSAICO_VIBE" \
  iris system-update --project .
```

Or flash directly via ESP-IDF in ROM Download Mode (automatically flashes `ui_apps.bin`):

```sh
idf.py -p PORT flash monitor
```

Replace `PORT` with your serial port name (for example `/dev/ttyUSB0` on Linux, `/dev/cu.usbserial-*` on macOS, or `COM3` on Windows). Exit the monitor with `Ctrl-]`.

### Host Simulator (No Hardware Required)

Build and launch the native 480x480 RGB565 simulator on macOS or Linux:

```sh
bash tools/build_host.sh
python3 tools/app_sim.py serve
```

Open `http://127.0.0.1:8791/` to interact with the UI and trigger virtual USB plug/unplug events.

## Project Structure and Component Reuse

```text
.
├── CMakeLists.txt           # Project entry and ui_apps flash registration
├── partitions.csv           # ESP-Mosaico 16 MiB layout (ABI 2 / layout 5)
├── sdkconfig.defaults       # ESP32-S31 USB Host, PSRAM, LittleFS, and FATFS defaults
├── main/                    # Thin composition root (main.c, app_gsp.c)
├── components/              # 14 acyclic ESP-IDF components (Tier 0/1 are UI-free)
├── skills/                  # Open-source Agent Skill for cross-project reuse
├── tools/                   # Build scripts, host simulator, and native test suites
├── docs/                    # Build, UART control, audio diagnostics, and CTD notes
└── website/                 # Mosaico Ideas listing metadata and assets
```

To reuse individual components (`usbh`, `app_jpeg`, `app_audio_codec`, `app_store`, `app_board`, `app_net`, `app_screen`, `app_display`) in another ESP-IDF project via `idf_component.yml`, `EXTRA_COMPONENT_DIRS`, or minimal vendor export, see [Reusable Components](components/README.md) and [Agent Skills](skills/README.md):

```sh
# Install the cross-project Agent Skill (Claude Code, Codex, Antigravity, Cursor, Gemini CLI):
npx skills add esp-mosaico/mosaico-idea-usb-host --skill esp-mosaico-usb-host-kit
```

## Running Tests

```sh
# Automated UI walk, partial-redraw verification, and bilingual overflow checks
bash tools/build_host.sh
python3 tools/app_sim.py walk --lang both
python3 tools/app_sim.py frames --lang both --strict

# Focused native USB Host, audio, and storage tests
python3 tools/test_uac_hs.py
python3 tools/test_uac_stream.py
python3 tools/tests/test_hcd_ctd.py
python3 tools/tests/test_yin_capture.py
python3 tools/tests/test_drive_probe.py
```

See [Build, Flash, and Test Guide](docs/build.md) and [`components/usbh/tests/README.md`](components/usbh/tests/README.md) for the complete 22-suite offline test list.

## Documentation

| Topic | Document |
| --- | --- |
| Build, flash, simulator, and tests | [docs/build.md](docs/build.md) |
| Reusable component catalog and recipes | [components/README.md](components/README.md) |
| USB Host API and ownership contracts | [components/usbh/README.md](components/usbh/README.md) |
| Audio codecs and file format specs | [components/app_audio_codec/README.md](components/app_audio_codec/README.md) |
| UART0 Iris control and snapshot guards | [docs/uart-control.md](docs/uart-control.md) |
| YIN, WAV, and TX PCM diagnostics | [docs/audio-diagnostics.md](docs/audio-diagnostics.md) |
| ESP32-S31 ISO CTD wrapper design | [docs/iso-ctd.md](docs/iso-ctd.md) |
| Agent Skills installation and export CLI | [skills/README.md](skills/README.md) |
| Contribution guidelines | [CONTRIBUTING.md](CONTRIBUTING.md) |
| Release history | [CHANGELOG.md](CHANGELOG.md) |

## Troubleshooting

- **PC does not detect the board while USB Host is running**: Expected, because USB-C is acting as a USB Host. Switch back via **Settings -> Vibe Mode** or hold the **AI** button on boot.
- **High-speed devices drop to Full-speed behind a USB Hub**: Expected on ESP32-S31, which has no hardware Split-Transaction (TT) engine. Plug high-bandwidth cameras or USB drives directly into the board port for 480 Mbps High-Speed operation.
- **Peripheral disconnects or fails to power on**: Single-port budget is 500 mA. Use an externally powered USB Hub for power-hungry peripherals or multi-device setups.
- **CMake cannot locate `ESP_MOSAICO_VIBE`**: Export `ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe` with initialized submodules before running `idf.py` or `tools/build.sh`.

## License

This project is licensed under the [Apache License 2.0](LICENSE). Third-party font licenses and component attributions are listed in [NOTICE.md](NOTICE.md).
