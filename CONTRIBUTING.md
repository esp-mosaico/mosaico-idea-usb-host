# Contributing to ESP-Mosaico USB Host

Pull requests for focused fixes, driver improvements, and documentation updates are welcome. Please keep each PR scoped to one clear change, write commit messages in English, and note how you verified the change.

## Code & Documentation Standards

- Follow the [ESP-IDF Style Guide](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/contribute/style-guide.html): 4-space indentation, LF line endings, component-prefixed public symbols, `static` file-local helpers, and `SPDX-License-Identifier: Apache-2.0` headers on all source files.
- Keep all public headers under `components/*/include/` self-contained and C++-compatible (`#ifdef __cplusplus extern "C" { #endif`).
- Keep the component dependency graph strictly acyclic: Tier 0 / Tier 1 components must never depend on `app_ui`, and `managed_components/` must never be edited directly (ESP32-S31 adaptations belong in `components/usbh/cmake/` and `components/usbh/tools/`).
- Never modify or format `/nand` or `/usb` volumes on mount failure (`format_if_mount_failed=false`), and treat Vibe Mode's `sysmeta` partition strictly as read-only.
- Keep `README.md` (English) and `README_CN.md` (Simplified Chinese) aligned whenever user-facing features, hardware requirements, or CLI commands change.

## Verification Checklist

Run the checks matching your change before opening a pull request (full commands in [`docs/build.md`](docs/build.md)):

| Area Changed | Required Checks |
| --- | --- |
| UI, strings, or layout | `bash tools/build_host.sh && python3 tools/app_sim.py walk --lang both && python3 tools/app_sim.py frames --lang both --strict` |
| USB Host drivers (`components/usbh/`) | Native C tests in `components/usbh/tests/`, `tools/test_uac_*.py`, `tools/test_txpcm.py`, `tools/tests/test_hcd_ctd.py`, and ESP32-S31 firmware build |
| Audio / YIN / codecs / storage | `tools/tests/test_wav_read.py`, `test_yin_capture.py`, `test_audio_capture_tuner.py`, `test_sine_interpolation.py`, `test_drive_probe.py` |
| Component exports / Agent Skill | `python3 skills/esp-mosaico-usb-host-kit/scripts/export_components.py --source . --recipe all --dry-run` |
| Firmware / CMake / `sdkconfig.defaults` | Clean `esp32s31` build via `bash tools/build.sh` with 0 errors and 0 warnings |

Keep local credentials, device IDs, private logs, and `build/` artifacts out of commits.
