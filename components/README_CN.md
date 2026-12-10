# 可复用 ESP-Mosaico / ESP32-S31 组件目录

* [English Version](./README.md)

本仓库的全部硬件驱动、媒体流水线与板级服务以 **14 个严格无环的 ESP-IDF 组件** 组织在 `components/` 下。所有 **Tier 0 / Tier 1** 组件均自带标准 `idf_component.yml`、具备 C++ 兼容头文件（`extern "C"`）且完全不依赖 `app_ui`，可独立复用到其他 ESP32-S31 / ESP-Mosaico 工程。

## 组件分层表

| 层级 | 组件 | 职责说明 | 内部依赖 | 零 UI 依赖 |
| --- | --- | --- | --- | --- |
| Tier 0 | [`app_types`](app_types/) | 共享值类型（`app_input_t`、`app_snapshot_t`、`app_lang_t`） | — | 是 |
| Tier 1 | [`usbh`](usbh/) | ESP32-S31 USB Host 协议栈（HID/XInput/MIDI/UVC/UAC1/MSC + 编译期补丁） | `app_types` | 是 |
| Tier 1 | [`app_audio_codec`](app_audio_codec/) | Ogg Opus 录播、MP3/WAV 解码与音频文件元数据读取 | — | 是 |
| Tier 1 | [`app_jpeg`](app_jpeg/) | ESP32-S31 硬件 JPEG 编解码 + PPA 缩放/镜像 + PSRAM 对齐分配 | — | 是 |
| Tier 1 | [`app_display`](app_display/) | 面向 `esp-gsp` 的 CO5300 480×480 OLED 显示与触摸适配 | — | 是 |
| Tier 1 | [`app_store`](app_store/) | 与 Vibe Mode 安全共存的 `/nand` SPI-NAND LittleFS 挂载与媒体索引 | `app_types` | 是 |
| Tier 1 | [`app_board`](app_board/) | Vibe Mode `sysmeta/vibe_prefs` 偏好继承、震动马达、电量与 AI/Boot 键 | `app_types` | 是 |
| Tier 1 | [`app_net`](app_net/) | 非阻塞 Wi-Fi STA（继承 Vibe Mode Wi-Fi）、mDNS 与 SNTP 校时 | `app_types` | 是 |
| Tier 1 | [`app_screen`](app_screen/) | 回调驱动的硬件 JPEG ESP-Iris 截屏后端 | `app_jpeg` | 是 |
| Tier 2 | [`app_ui`](app_ui/) | 纯 C 480×480 RGB565 界面核心、`app_gfx` 与宿主机模拟器 | `app_types` | 界面核心 |
| Tier 2 | [`app_pics`](app_pics/) | PSRAM 异步 JPEG 解码 LRU 缓存与 PPA 缩放裁剪辅助 | `app_jpeg`、`app_ui`、`usbh` | 依赖 `app_gfx` |
| Tier 2 | [`app_cam`](app_cam/) | UVC 帧借用信箱、MJPEG/YUY2 解码、拍照与延时摄影 | `usbh`、`app_jpeg`、`app_pics`、`app_store`、`app_ui` | 依赖 `app_ui` |
| Tier 2 | [`app_audio`](app_audio/) | 48 kHz 混音器（ES8311 + UAC1）、合成器、YIN 调音、Opus 录音与 `AUD1` 诊断 | `app_audio_codec`、`app_store`、`usbh`、`app_ui` | 依赖 `app_ui` |
| Tier 2 | [`app_lib`](app_lib/) | NAND 媒体库与 U 盘目录浏览、文本阅读、拷贝及探针工作线程 | `app_store`、`app_pics`、`app_jpeg`、`app_audio_codec`、`app_audio`、`usbh`、`app_ui` | 依赖 `app_ui` |

> **工作区依赖提示**：`app_store`、`app_board`、`app_audio` 与 `app_display` 依赖 `esp-mosaico-bsp`；`app_board`、`app_net` 与 `app_screen` 依赖 `esp_mosaico_app_recovery` / `esp_iris`。在目标工程的 `main/idf_component.yml` 中由 `ESP_MOSAICO_VIBE` 工作区提供即可。

## 在其他工程中复用的三种方式

### 方式一：通过 ESP-IDF Component Manager 直接引用 Git（推荐）

使用配套脚本自动生成最小依赖闭包的 `idf_component.yml` 片段：

```sh
python3 skills/esp-mosaico-usb-host-kit/scripts/export_components.py \
  --mode idf-yml \
  --git https://github.com/esp-mosaico/mosaico-idea-usb-host.git \
  --recipe usb-host
```

或在目标工程的 `main/idf_component.yml` 中直接声明：

```yaml
dependencies:
  app_types:
    git: https://github.com/esp-mosaico/mosaico-idea-usb-host.git
    path: components/app_types
  usbh:
    git: https://github.com/esp-mosaico/mosaico-idea-usb-host.git
    path: components/usbh
```

### 方式二：Git Submodule + `EXTRA_COMPONENT_DIRS`

将本仓库作为子模块（如 `deps/usb-host`）引入，再在根目录 `CMakeLists.txt` 中按需加入组件路径：

```sh
python3 skills/esp-mosaico-usb-host-kit/scripts/export_components.py \
  --mode cmake --prefix deps/usb-host --recipe usb-platform
```

### 方式三：导出最小依赖闭包至本地 `components/`

```sh
python3 skills/esp-mosaico-usb-host-kit/scripts/export_components.py \
  --recipe usb-host --target /path/to/your-esp-project
```

脚本会完整复制传递依赖（保留 `usbh/cmake/` 与 `usbh/tools/` 补丁），并打印所需的 `PRIV_REQUIRES` 与 `sdkconfig.defaults` 配置项。

## 配套 AI Agent Skill

开源 Skill 位于 [`skills/esp-mosaico-usb-host-kit/`](../skills/esp-mosaico-usb-host-kit/SKILL.md)，安装说明见 [`skills/README.md`](../skills/README.md)。
