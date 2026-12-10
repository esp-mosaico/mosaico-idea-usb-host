# Third-Party Notices and Attributions

## Application Source Code

Original source code, scripts, and CMake build integrations in this repository are licensed under the [Apache License 2.0](LICENSE).

## Bundled Fonts (SIL Open Font License 1.1)

The UI and device presentation assets embed subsets of the following open-source typefaces, whose license texts are included in this repository:

- **Inter** (`ui/fonts/MosaicoText.ttf`) — Copyright 2020 The Inter Project Authors ([github.com/rsms/inter](https://github.com/rsms/inter)). License: [`ui/fonts/LICENSE-Inter.txt`](ui/fonts/LICENSE-Inter.txt).
- **Doto (Black)** (`ui/fonts/Doto-Black.ttf`) — Copyright 2024 The Doto Project Authors ([github.com/oliverlalan/Doto](https://github.com/oliverlalan/Doto)). License: [`ui/fonts/OFL-Doto.txt`](ui/fonts/OFL-Doto.txt).
- **Noto Sans SC** (`ui/fonts/NotoSansSC-Regular.otf`, `ui/fonts/NotoSansSC-Medium.otf`, `device/NotoSansSC-Idea.otf`) — Copyright 2014–2026 Adobe / Google ([fonts.google.com/noto/specimen/Noto+Sans+SC](https://fonts.google.com/noto/specimen/Noto+Sans+SC)). Licenses: [`ui/fonts/OFL-NotoSansSC.txt`](ui/fonts/OFL-NotoSansSC.txt) and [`device/OFL-NotoSansSC.txt`](device/OFL-NotoSansSC.txt).

## External Dependencies

Firmware builds pull upstream ESP-IDF, ESP-Mosaico framework components (`esp-mosaico-bsp`, `esp_iris`, Recovery), and Espressif / community IDF Component Registry packages declared in `main/idf_component.yml` and `components/*/idf_component.yml` (`espressif/usb`, `usb_host_hid`, `usb_host_uvc`, `usb_host_uac`, `usb_host_msc`, `esp_audio_codec`, `media_lib_sal`, `esp-gsp`, `lvgl`, `mdns`, `spi_nand_flash`, `dhara`, `joltwallet/littlefs`). Each external package retains its own upstream license and copyright notices.
