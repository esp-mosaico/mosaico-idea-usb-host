# Build, Flash, and Test Guide

* [中文版](./build_CN.md)

## Required Checkouts

This ESP-IDF project targets **ESP-Mosaico** (`esp32s31`, 16 MiB Flash) and uses two read-only upstream checkouts:

1. **Pinned ESP-IDF** (`master` at commit `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe`):
   ```sh
   git clone https://github.com/espressif/esp-idf "$HOME/.espressif/esp-idf-pinned-7b9"
   git -C "$HOME/.espressif/esp-idf-pinned-7b9" checkout 7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe
   git -C "$HOME/.espressif/esp-idf-pinned-7b9" submodule update --init --recursive
   "$HOME/.espressif/esp-idf-pinned-7b9/install.sh" esp32s31
   ```
2. **ESP-Mosaico Vibe workspace** (supplies `esp-mosaico-bsp`, `esp_iris`, Recovery components, and `mosaico.py`):
   ```sh
   git clone --recursive https://github.com/esp-mosaico/esp-mosaico-vibe /path/to/esp-mosaico-vibe
   export ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe
   ```

## Build Firmware

### Using `idf.py` Directly

```sh
source "$HOME/.espressif/esp-idf-pinned-7b9/export.sh"
export ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe

idf.py set-target esp32s31
idf.py build
```

### Using `tools/build.sh` (Includes Optional `.irisfw` Bundle)

```sh
export ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe
# Optional: set APP_IRIS_PYTHON to also build build/usb_host-system-update.irisfw
bash tools/build.sh
```

`tools/build.sh` verifies the pinned ESP-IDF commit, builds `build/usb_host.bin` and `build/ui_apps.bin`, and prints the ELF SHA-256.

## Install onto ESP-Mosaico

### Recommended: System Update via Vibe Mode (`mosaico.py`)

Enter **Vibe Mode** on the device (hold the **AI** button while powering on, or select **Settings -> Vibe Mode** if USB Host is already running), connect the USB-C cable to your computer, and run:

```sh
python3 "$ESP_MOSAICO_VIBE/submodule/esp-mosaico-utils/mosaico-tools/mosaico.py" \
  --workspace "$ESP_MOSAICO_VIBE" \
  iris system-update --project .
```

### Direct Native Flash (ROM Download Mode)

For blank boards or low-level recovery, flash via ESP-IDF directly (includes `ui_apps.bin` automatically):

```sh
idf.py -p SERIAL_PORT flash monitor
```

While USB Host is running, the onboard USB-C port operates in Host mode and will not enumerate on a PC. Always return to **Vibe Mode** (**Settings -> Vibe Mode** or hold **AI** on boot) before re-flashing over USB-C.

## Host UI Simulator (No Hardware Required)

Build and run the native 480x480 RGB565 simulator on macOS or Linux (requires `cc`, Python 3.10+, Pillow, NumPy):

```sh
bash tools/build_host.sh

# Interactive browser preview with virtual USB plug buttons (http://127.0.0.1:8791/)
python3 tools/app_sim.py serve

# Automated UI walk, partial-redraw consistency, and bilingual layout overflow check
python3 tools/app_sim.py walk --lang both
python3 tools/app_sim.py audio --lang both
python3 tools/app_sim.py frames --lang both --strict
```

## Native Unit Tests

All native C/Python tests run offline without hardware:

```sh
# USB Host class & HCD tests
python3 tools/test_uac_hs.py
python3 tools/test_uac_stream.py
python3 tools/test_uac_cleanup.py
python3 tools/test_txpcm.py
python3 tools/tests/test_uac_submit_order.py
python3 tools/tests/test_hcd_ctd.py

# Audio, YIN tuner, WAV & storage probes
python3 tools/tests/test_wav_read.py
python3 tools/tests/test_yin_capture.py
python3 tools/tests/test_audio_capture_tuner.py
python3 tools/tests/test_sine_interpolation.py
python3 tools/tests/test_drive_probe.py

# Serial gateway guards
python3 tools/tests/test_gateway_serial_safe.py
python3 tools/tests/test_gateway_serial_screen_safe.py
python3 tools/tests/test_gateway_serial_screen_snapshot_safe.py
```

For USB Host C unit tests under `components/usbh/tests/`, see [`components/usbh/tests/README.md`](../components/usbh/tests/README.md).
