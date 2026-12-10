# Changelog

* [中文版](./CHANGELOG_CN.md)

All notable changes to **ESP-Mosaico USB Host** are documented in this file.

## [0.1.0] - 2026-12-10

### Added

- **18-in-1 USB Host application** for ESP-Mosaico (`esp32s31`):
  - **USB Keyboard**: Typewriter (NAND notes), 18-key Key Piano with octave shift, global arrow-key navigation, and Wi-Fi password input.
  - **USB Mouse**: 5-ink Paint canvas exporting JPEGs to Gallery, plus global pointer and scroll wheel navigation.
  - **HID and XInput Gamepad**: Comet full-screen arcade game with collision rumble feedback, plus live Pad Test for buttons, dual sticks, LT/RT triggers, and motors.
  - **UVC Camera**: Hardware-accelerated MJPEG and YUY2 live preview, full-screen Mirror, 2/5/10/30/60 s Time-lapse capture, and onboard Gallery.
  - **USB MIDI**: Class-compliant MIDI 1.0 8-voice polyphonic Synth (Sine, Square, Saw, Triangle).
  - **UAC1 Audio**: 16 kHz Ogg Opus Recorder, 48 kHz live Monitor, YIN 6-string guitar Tuner (`E2`-`E4`), and MP3/WAV/Ogg Opus Playback.
  - **USB Mass Storage (MSC)**: FAT/FAT32/exFAT file browser with long filenames, photo and UTF-8 text viewer, 16 KiB chunked hot-unplug-safe audio streaming, and one-tap backup to `USB_HOST/`.
  - **USB Inspector**: Live VID:PID, manufacturer, bus speed, multi-tier hub topology, per-device and total 500 mA power budget, raw HID/MIDI input preview, and explicit incompatibility diagnostics.
- **14 acyclic ESP-IDF components (`components/`)**: Layered, C++-compatible (`extern "C"`), Apache-2.0 components with zero UI dependency across Tier 0 and Tier 1.
- **Open-source Agent Skill (`skills/esp-mosaico-usb-host-kit`)**: Supports cross-project reuse via `idf_component.yml`, `EXTRA_COMPONENT_DIRS`, or minimal vendor export.
- **Safe Vibe Mode coexistence**: Read-only inheritance of `sysmeta/vibe_prefs` and `sysmeta/shared` Wi-Fi credentials, isolated storage under `/nand/usb_host/`, and dual return paths (**Settings -> Vibe Mode** and hold **AI** on boot).

### Verification

- **ESP32-S31 firmware and bundle**: Reproducible zero-warning 16 MiB Flash build; `.irisfw` System Update Bundle verified against Recovery ABI 2 / layout 5 with all data partitions bundled.
- **22 native test suites and host simulator**: All C/Python unit tests (including HID descriptor parser under ASan + UBSan, UVC/UAC/HCD CTD/MSC, YIN tuner, drive probe, 56 serial-guard tests, and Skill exporter) and 80-frame bilingual host simulator checks passed with 0 text overflow and 0 stale partial-redraw pixels.
- **ESP-Mosaico hardware validation**: Flashed and verified on ESP32-S31 hardware with exact ELF SHA-256 match, healthy FreeRTOS task stack margins across all 15 tasks, live mic recording -> Ogg Opus NAND storage -> playback -> delete cycle, clean 480x480 screenshots, and `crash_count=0`.
