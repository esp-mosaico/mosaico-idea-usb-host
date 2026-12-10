# Reusable ESP-Mosaico / ESP32-S31 Components

* [中文版](./README_CN.md)

All hardware drivers, media pipelines, and board services in this repository are organized as **14 strictly acyclic ESP-IDF components** under `components/`. Every **Tier 0 / Tier 1** component has zero dependency on `app_ui`, includes its own `idf_component.yml`, and can be reused independently in other ESP32-S31 / ESP-Mosaico projects.

## Component Catalog

| Layer | Component | Purpose | Internal Deps | UI-Free? |
| --- | --- | --- | --- | --- |
| Tier 0 | [`app_types`](app_types/) | Shared value types (`app_input_t`, `app_snapshot_t`, `app_lang_t`) | — | Yes |
| Tier 1 | [`usbh`](usbh/) | ESP32-S31 USB Host (HID/XInput/MIDI/UVC/UAC1/MSC + S31 CMake patches) | `app_types` | Yes |
| Tier 1 | [`app_audio_codec`](app_audio_codec/) | Ogg Opus recorder/player, MP3/WAV decoder & file metadata | — | Yes |
| Tier 1 | [`app_jpeg`](app_jpeg/) | ESP32-S31 hardware JPEG decode/encode + PPA scale/mirror + PSRAM alloc | — | Yes |
| Tier 1 | [`app_display`](app_display/) | CO5300 480×480 OLED + touch adapter for `esp-gsp` | — | Yes |
| Tier 1 | [`app_store`](app_store/) | Safe `/nand` SPI-NAND LittleFS mount (coexists with Vibe Mode) + index | `app_types` | Yes |
| Tier 1 | [`app_board`](app_board/) | Vibe Mode `sysmeta/vibe_prefs` inheritance, haptics, battery, AI/Boot keys | `app_types` | Yes |
| Tier 1 | [`app_net`](app_net/) | Non-blocking Wi-Fi STA (inherits Vibe Mode Wi-Fi), mDNS, SNTP | `app_types` | Yes |
| Tier 1 | [`app_screen`](app_screen/) | Callback-driven hardware-JPEG ESP-Iris screenshot backend | `app_jpeg` | Yes |
| Tier 2 | [`app_ui`](app_ui/) | Pure C 480×480 RGB565 UI + `app_gfx` + host simulator | `app_types` | UI core |
| Tier 2 | [`app_pics`](app_pics/) | Async PSRAM JPEG LRU cache + PPA fit/crop/mirror helper | `app_jpeg`, `app_ui`, `usbh` | Needs `app_gfx` |
| Tier 2 | [`app_cam`](app_cam/) | UVC mailbox/loan worker, MJPEG/YUY2 decode, photo & timelapse | `usbh`, `app_jpeg`, `app_pics`, `app_store`, `app_ui` | Uses `app_ui` |
| Tier 2 | [`app_audio`](app_audio/) | 48 kHz mixer (ES8311 + UAC1), synth/drums, YIN tuner, Opus rec, AUD1 | `app_audio_codec`, `app_store`, `usbh`, `app_ui` | Uses `app_ui` |
| Tier 2 | [`app_lib`](app_lib/) | NAND media library + USB FAT drive browser/text/copy/probe worker | `app_store`, `app_pics`, `app_jpeg`, `app_audio_codec`, `app_audio`, `usbh`, `app_ui` | Uses `app_ui` |

> **Workspace components**: `app_store`, `app_board`, `app_audio`, and `app_display` use `esp-mosaico-bsp`; `app_board`, `app_net`, and `app_screen` use `esp_mosaico_app_recovery` / `esp_iris`. Provide those from your ESP-Mosaico workspace (`ESP_MOSAICO_VIBE`) in your app's `main/idf_component.yml`.

## Three Ways to Reuse in Another Project

### Option A — ESP-IDF Component Manager (`idf_component.yml` via Git)

Generate the exact dependency block automatically with the bundled script:

```bash
python3 skills/esp-mosaico-usb-host-kit/scripts/export_components.py \
  --mode idf-yml \
  --git https://github.com/esp-mosaico/mosaico-idea-usb-host.git \
  --recipe usb-host
```

Or add directly in your project's `main/idf_component.yml`:

```yaml
dependencies:
  app_types:
    git: https://github.com/esp-mosaico/mosaico-idea-usb-host.git
    path: components/app_types
  usbh:
    git: https://github.com/esp-mosaico/mosaico-idea-usb-host.git
    path: components/usbh
```

### Option B — Git Submodule + `EXTRA_COMPONENT_DIRS`

Add this repo as a submodule (e.g. `deps/usb-host`) and reference only the components you need in your root `CMakeLists.txt`:

```cmake
list(APPEND EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/deps/usb-host/components/app_types"
    "${CMAKE_CURRENT_LIST_DIR}/deps/usb-host/components/usbh")
```

Or generate that snippet automatically:

```bash
python3 skills/esp-mosaico-usb-host-kit/scripts/export_components.py \
  --mode cmake --prefix deps/usb-host --recipe usb-platform
```

### Option C — Vendor Minimal Dependency Closure (Copy)

```bash
python3 skills/esp-mosaico-usb-host-kit/scripts/export_components.py \
  --recipe usb-host --target /path/to/your-esp-project
```

This copies the exact transitive closure (preserving `usbh/cmake/` and `usbh/tools/`) and prints the required `PRIV_REQUIRES` and `sdkconfig.defaults` entries.

## For AI Coding Agents

Install the open-source Agent Skill at [`skills/esp-mosaico-usb-host-kit/`](../skills/esp-mosaico-usb-host-kit/SKILL.md) — see [`skills/README.md`](../skills/README.md) for one-line install commands across Claude Code, Codex, Antigravity, Cursor, and Gemini CLI.
