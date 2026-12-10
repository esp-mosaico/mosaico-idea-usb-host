| 支持的芯片 | ESP32-S31 |
| ---------- | --------- |

# ESP-Mosaico USB 主机

* [English Version](./README.md)

**ESP-Mosaico USB 主机** 是面向 [ESP-Mosaico](https://github.com/esp-mosaico)（`ESP32-S31`）的 ESP-IDF 应用及模块化组件套件。通过标准 USB-C 转 USB-A OTG 转接头（或直连 USB-C 线），即可将开发板作为独立 USB 主机使用，支持键盘、鼠标、HID/XInput 游戏手柄、USB MIDI 键盘、UVC 摄像头、UAC1 音频设备、FAT32 U 盘以及多级 USB Hub。

```text
USB 外设 / 集线器
  -> usbh（HID / XInput / MIDI / UVC / UAC1 / MSC）
  -> app_cam / app_audio / app_lib / app_pics
  -> app_ui（480x480 RGB565）-> app_display（ESP-GSP / CO5300 OLED）
```

![ESP-Mosaico USB 主机总览](website/covers/cover-hero.png)

## 概述

接入任意受支持的 USB 外设后，系统会自动识别设备类别并在 480×480 OLED 屏幕底部弹出快捷启动卡片。内置 18 款微应用，覆盖 7 大类外设、离线媒体资料库与实时 USB 总线检查器。

主要工程特性：

- **14 个无环 ESP-IDF 组件**：全部驱动、媒体引擎与板级服务拆分至 `components/`，`main/` 仅为薄装配入口；Tier 0 与 Tier 1 组件均具备 C++ 兼容头文件（`extern "C"`）与独立 `idf_component.yml`，完全不依赖 `app_ui`。
- **硬件加速图像与可靠音频流水线**：UVC 摄像头采用 ESP32-S31 硬件 JPEG 编解码与 PPA 缩放；48 kHz 混音引擎同时驱动板载 ES8311 与 UAC1 外设，内置 8 复音合成器、YIN 音高检测与 16 kHz Ogg Opus 录音；U 盘播放采用 16 KiB 分块 PSRAM 流式读取，热拔插不死机。
- **与 Vibe Mode 安全共存**：只读继承 `sysmeta` 中保存的语言、亮度、触觉与 Wi-Fi 配置；用户数据严格隔离存放于 `/nand/usb_host/`；绝不自动格式化 `/nand` 或 U 盘。
- **宿主机 RGB565 模拟器与离线测试**：与板载完全一致的纯 C 界面可在 macOS / Linux 直接编译，用于浏览器交互预览与自动化回归检查。

## 支持的外设与内置应用

| 外设类别 | 内置应用 | 主要能力 |
| --- | --- | --- |
| USB 键盘 | 打字机、键盘钢琴、笔记库 | 实体键盘专注写作并存至板载 NAND（按 `Esc` 保存退出）、18 键字母钢琴与八度切换、全局方向键导航及 Wi-Fi 密码输入 |
| USB 鼠标 | 鼠标画板、全局指针 | 5 色画板（左键画、右键擦、滚轮调粗细、JPEG 导出至相册）及全界面光标与滚轮操作 |
| HID / XInput 手柄 | 彗星、手柄测试 | 全屏躲避陨石街机（撞击触发手柄马达震动，支持触屏）及全按键、双摇杆、扳机深度与震动实时检测 |
| UVC 摄像头 | 相机、镜子、延时摄影、相册 | 硬件加速 MJPEG 与 YUY2 实时取景与帧率显示、全屏镜像、2/5/10/30/60 秒定时抓拍及板载相册浏览 |
| USB MIDI | 合成器 | 标准 USB MIDI 1.0 8 复音合成器，支持正弦、方波、锯齿、三角 4 种波形，输出至板载喇叭或 USB 耳机 |
| UAC1 音频 | 录音机、监听、调音器、回放 | 16 kHz Ogg Opus 录音、48 kHz 实时耳返监听、YIN 六弦吉他调音器（`E2`-`E4`）、MP3/WAV/Opus 播放 |
| U 盘（MSC） | 文件浏览、拷到 U 盘 | 支持 FAT/FAT32/exFAT 与中文长文件名、看图、读 UTF-8 文本、热拔插安全播歌，一键备份资料至 `USB_HOST/` |
| 任意外设 / 集线器 | 设备检查器 | 实时查看 VID:PID、厂商名、总线速率、Hub 拓扑、单口及总线 500 mA 电流预算、原始输入与明确不兼容原因 |

未接入外设时，离线 **资料库**（相册、笔记、回放）、触屏 **键盘钢琴**、触屏 **彗星** 以及使用板载麦克风的 **调音器** 均可直接使用。

![创作与影像工坊](website/covers/cover-creative.png)

![音乐与音频实验室](website/covers/cover-audio-midi.png)

![手柄娱乐与随身 U 盘影音中枢](website/covers/cover-play-storage.png)

![随身 USB 设备检查器与资料导出](website/covers/cover-inspector.png)

### 外设兼容性

| 外设类别 | 支持情况 | 说明 |
| --- | --- | --- |
| HID 键盘 / 鼠标 / 媒体键 / 旋钮 | 支持 | 完整 HID 报告描述符解析，支持多按键与滚轮 |
| HID / XInput 游戏手柄 | 支持 | 内置按键与轴向归一化及马达震动反馈 |
| USB MIDI 键盘 / 控制器 | 支持 | 标准 USB Audio/MIDI 1.0 类协议 |
| UVC 摄像头 | 支持 | 支持硬件加速 MJPEG 与 YUY2；仅 H.264 摄像头会显示明确不支持原因 |
| UAC1 麦克风 / 耳机 / 声卡 | 支持 | 支持 USB Audio 1.0；纯 UAC2 设备会显示明确不支持原因 |
| U 盘 / 读卡器（MSC） | 支持 | 支持 FAT/FAT32/exFAT 与长文件名，绝不自动格式化存储介质 |
| USB 集线器（含多级级联） | 支持 | 因 ESP32-S31 无硬件拆包引擎，接入集线器后总线自动降为全速 |
| UAC2 声卡 / USB 网卡（NCM） | 暂不支持 | 检查器可完整枚举并在界面显示具体原因 |

## 硬件准备

- **ESP-Mosaico** 开发板（`esp32s31`，16 MiB Flash，无需额外扩展板）
- **USB-C 转 USB-A OTG 转接头**或 USB-C 直连外设线
- 可选：**外接供电 USB Hub**（同时连接多台外设或总申报电流超过 **500 mA** 时使用）

### 返回 Vibe Mode

运行本应用期间，板载 USB-C 接口工作在 **USB Host 模式**，连接电脑不会枚举为串口或 ESP-Iris 设备。可通过以下任一方式返回 Vibe Mode：

1. **应用内切换（推荐）**：在主界面右上角进入 **设置 -> Vibe Mode -> 确定**。
2. **硬件按键兜底**：断电或复位后，**按住机身 AI 键开机**。

## 快速开始

### 环境准备

源码构建依赖两份只读上游仓库（详细步骤见[构建、烧录与测试指南](docs/build_CN.md)）：

1. **固定版本 ESP-IDF**：`master` 分支提交 `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe`，并安装 `esp32s31` 工具链。
2. **ESP-Mosaico Vibe 工作区**：环境变量 `ESP_MOSAICO_VIBE` 指向已初始化子模块（`esp-mosaico-bsp` 与 `esp-mosaico-utils`）的仓库目录。

### 编译与烧录

```sh
source "$IDF_PATH/export.sh"
export ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe

idf.py set-target esp32s31
idf.py build
```

或使用构建脚本（设置 `APP_IRIS_PYTHON` 可同时生成 `build/usb_host-system-update.irisfw`）：

```sh
bash tools/build.sh
```

通过 **Vibe Mode** 安装至 ESP-Mosaico（推荐）：

```sh
python3 "$ESP_MOSAICO_VIBE/submodule/esp-mosaico-utils/mosaico-tools/mosaico.py" \
  --workspace "$ESP_MOSAICO_VIBE" \
  iris system-update --project .
```

或在 ROM Download Mode 下直接使用 ESP-IDF 烧录（自动包含 `ui_apps.bin`）：

```sh
idf.py -p PORT flash monitor
```

将 `PORT` 替换为实际串口名（如 Linux 下的 `/dev/ttyUSB0`、macOS 下的 `/dev/cu.usbserial-*` 或 Windows 下的 `COM3`），按 `Ctrl-]` 退出串口监视器。

### 宿主机模拟器（无需硬件）

在 macOS 或 Linux 上编译并启动本地 480×480 RGB565 模拟器：

```sh
bash tools/build_host.sh
python3 tools/app_sim.py serve
```

在浏览器打开 `http://127.0.0.1:8791/` 即可体验界面交互与虚拟 USB 外设插拔。

## 目录结构与组件复用

```text
.
├── CMakeLists.txt           # 工程配置与 ui_apps 分区烧录注册
├── partitions.csv           # ESP-Mosaico 16 MiB 分区表（ABI 2 / layout 5）
├── sdkconfig.defaults       # ESP32-S31 USB Host、PSRAM、LittleFS 与 FATFS 默认配置
├── main/                    # 薄装配入口（main.c、app_gsp.c）
├── components/              # 14 个无环 ESP-IDF 组件（Tier 0/1 零 UI 依赖）
├── skills/                  # 面向跨项目复用的开源 Agent Skill
├── tools/                   # 构建脚本、宿主机模拟器与原生测试集
├── docs/                    # 构建、UART 控制、音频诊断与 CTD 技术文档
└── website/                 # Mosaico Ideas 发布页文案与封面资源
```

如需在其他 ESP-IDF 工程中通过 `idf_component.yml`、`EXTRA_COMPONENT_DIRS` 或最小闭包导出单独复用 `usbh`、`app_jpeg`、`app_audio_codec`、`app_store`、`app_board`、`app_net`、`app_screen`、`app_display` 等组件，请参阅[可复用组件目录](components/README_CN.md)与 [Agent Skills](skills/README.md)：

```sh
# 安装跨项目 Agent Skill（支持 Claude Code、Codex、Antigravity、Cursor、Gemini CLI）：
npx skills add esp-mosaico/mosaico-idea-usb-host --skill esp-mosaico-usb-host-kit
```

## 运行测试

```sh
# 自动化全页巡检、局部刷新一致性与双语布局溢出检查
bash tools/build_host.sh
python3 tools/app_sim.py walk --lang both
python3 tools/app_sim.py frames --lang both --strict

# USB Host、音频与存储离线原生测试
python3 tools/test_uac_hs.py
python3 tools/test_uac_stream.py
python3 tools/tests/test_hcd_ctd.py
python3 tools/tests/test_yin_capture.py
python3 tools/tests/test_drive_probe.py
```

完整 22 套离线单测清单请参阅[构建、烧录与测试指南](docs/build_CN.md)及 [`components/usbh/tests/README.md`](components/usbh/tests/README.md)。

## 相关文档

| 主题 | 文档 |
| --- | --- |
| 构建、烧录、模拟器与测试 | [docs/build_CN.md](docs/build_CN.md) |
| 可复用组件目录与集成方式 | [components/README_CN.md](components/README_CN.md) |
| USB Host 接口与所有权契约 | [components/usbh/README.md](components/usbh/README.md) |
| 音频编解码与文件格式说明 | [components/app_audio_codec/README.md](components/app_audio_codec/README.md) |
| UART0 Iris 控制与截屏守卫 | [docs/uart-control.md](docs/uart-control.md) |
| YIN、WAV 与 TX PCM 诊断协议 | [docs/audio-diagnostics.md](docs/audio-diagnostics.md) |
| ESP32-S31 ISO CTD 适配说明 | [docs/iso-ctd.md](docs/iso-ctd.md) |
| Agent Skills 安装与导出工具 | [skills/README.md](skills/README.md) |
| 贡献指南 | [CONTRIBUTING.md](CONTRIBUTING.md) |
| 更新日志 | [CHANGELOG_CN.md](CHANGELOG_CN.md) |

## 常见问题

- **应用运行中连接电脑无法识别串口或 USB 设备**：属于正常行为（USB-C 已切为 Host 模式）。请通过 **设置 -> Vibe Mode** 或**按住 AI 键开机**返回 Vibe Mode。
- **接上 USB Hub 后高速设备显示全速**：ESP32-S31 无硬件拆包引擎，接入 Hub 后总线会自动降为全速以兼容低/全速设备；如需 480 Mbps 高速带宽请直插板载接口。
- **外设供电不足或反复掉线**：板载单口电流预算为 500 mA，高功耗设备或多外设组合请使用带独立供电的 USB Hub。
- **CMake 提示找不到 `ESP_MOSAICO_VIBE`**：请先导出 `ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe` 并确保子模块已初始化，详见[构建、烧录与测试指南](docs/build_CN.md)。

## 许可证

本项目源码遵循 [Apache License 2.0](LICENSE) 开源许可；第三方字体许可与组件署名见 [NOTICE.md](NOTICE.md)。
