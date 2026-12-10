---
name: esp-mosaico-usb-host-kit
description: >-
  Reusable ESP32-S31 / ESP-Mosaico modular component library and engineering
  reference from ESP-Mosaico USB Host. Activate whenever building, porting, or
  debugging ESP-Mosaico or ESP32-S31 projects that need: USB Host (HID
  keyboard/mouse/gamepad, XInput, MIDI, UVC MJPEG/YUY2 webcam, UAC1 USB
  mic/speaker, FAT USB flash drive MSC, hubs), hardware JPEG/PPA scaling,
  Ogg Opus recording or MP3/WAV/Opus audio playback, 48 kHz ES8311+UAC1 audio
  mixing/YIN tuner, safe `/nand` SPI-NAND LittleFS coexistence with Vibe Mode,
  Vibe Mode `sysmeta/vibe_prefs` and `sysmeta/shared` Wi-Fi settings
  inheritance, non-blocking Wi-Fi STA + SNTP/mDNS, callback-based ESP-Iris
  hardware-JPEG screenshots, CO5300 GSP display setup, or host-side RGB565 UI
  simulation without hardware.
---

# ESP-Mosaico USB Host & Modular Component Kit

本 Skill 沉淀自开源项目 **ESP-Mosaico USB Host**（`esp-mosaico/mosaico-idea-usb-host`）在 ESP32-S31 上经过真机与 20+ 项原生测试验证的 **14 个无环 ESP-IDF 组件**，帮助任意项目与 AI Agent 按需复用组件源码、依赖配置、ESP32-S31 硬件避坑经验与离线回归方法。

- **仓库内组件目录**：`components/`（见仓库根目录 `components/README.md`）
- **最小应用装配范例**：`main/main.c` + `main/app_gsp.c`
- **目标硬件**：ESP32-S31（16 MiB Flash + PSRAM + 128 MiB SPI-NAND + 480×480 CO5300 OLED + ES8311 + USB-C）

---

## 1. 组件分层与无环依赖图（DAG）

所有驱动、媒体引擎与板级服务均位于 `components/`，构成严格无环依赖图；`Tier 0` / `Tier 1` 组件均自带 `idf_component.yml` 且**完全不依赖 `app_ui`**，可任意单拆复用。

```text
Tier 0 (零依赖值类型)
  └─ app_types (app_types.h: 设备快照、归一化输入事件、app_lang_t)

Tier 1 (零 UI 依赖，自带 idf_component.yml，任意 ESP32-S31 / ESP-Mosaico 项目可直接复用)
  ├─ usbh             ← app_types                   (HID/XInput/MIDI/UVC/UAC1/MSC + S31 编译期补丁)
  ├─ app_audio_codec ← (独立)                       (Ogg Opus 录/播 + MP3/WAV 播放 + 时长探测)
  ├─ app_jpeg        ← (独立)                       (S31 硬件 JPEG 编解码 + PPA 缩放/镜像 + PSRAM 对齐分配)
  ├─ app_display      ← esp-gsp, esp-mosaico-bsp     (CO5300 OLED + 触摸适配)
  ├─ app_store       ← app_types, bsp, littlefs    (安全挂载 /nand 与 Vibe Mode 共存 + 媒体索引)
  ├─ app_board       ← app_types, bsp, recovery    (继承 Vibe Mode sysmeta/vibe_prefs + 震动/电量/AI&Boot 键)
  ├─ app_net         ← app_types, recovery, wifi   (非阻塞 Wi-Fi STA + 继承 Vibe Mode Wi-Fi + mDNS + SNTP)
  └─ app_screen      ← app_jpeg, esp_iris          (回调驱动硬件 JPEG 截屏后端，零 UI/GSP 依赖)

Tier 2 (UI 与媒体流水线)
  ├─ app_ui          ← app_types                   (纯 C 480×480 RGB565 UI + app_gfx + 主机模拟器)
  ├─ app_pics        ← app_types, app_jpeg, app_ui, usbh     (PSRAM 异步 LRU 图像解码缓存 + app_pics_fit)
  ├─ app_cam         ← usbh, app_jpeg, app_pics, app_store, app_ui  (UVC 帧借用信箱 + 拍照/延时摄影)
  ├─ app_audio       ← app_types, app_audio_codec, app_store, usbh, app_ui  (48 kHz 混音器/合成器/YIN/录音/导入)
  └─ app_lib         ← app_types, app_store, app_pics, app_jpeg, app_audio_codec, app_audio, usbh, app_ui (媒体库 + U 盘浏览/拷贝/诊断)
```

---

## 2. 按需复用速查表（Pick-and-Choose Recipes）

在外部项目中只需取最小闭环，不必整仓照搬 `main/` 或 `app_ui`：

| 目标能力 | 导出参数 | 最小组件闭环 | 对应深度参考 |
| --- | --- | --- | --- |
| USB 外设（键鼠/手柄/MIDI/摄像头/UAC1/U 盘） | `--recipe usb-host` | `app_types` + `usbh`（保留 `cmake/` 与 `tools/`） | [references/usb-host-stack.md](references/usb-host-stack.md) |
| 硬件 JPEG 编解码、PPA 缩放裁剪镜像 | `--recipe jpeg` | `app_jpeg` | [references/media-audio-camera-jpeg.md](references/media-audio-camera-jpeg.md) |
| Ogg Opus 录音、MP3/WAV/Opus 播放与时长探测 | `--recipe audio-codec` | `app_audio_codec` | [references/media-audio-camera-jpeg.md](references/media-audio-camera-jpeg.md) |
| UVC 摄像头预览/拍照/延时摄影流水线 | `--components app_cam` | `app_cam` 及其传递依赖（或参考其信箱模式自建消费者） | [references/media-audio-camera-jpeg.md](references/media-audio-camera-jpeg.md) |
| 48 kHz 实时混音器（ES8311 + UAC1 + 合成器/YIN） | `--components app_audio` | 参考 `app_audio` 双线程分离与环形缓冲设计 | [references/media-audio-camera-jpeg.md](references/media-audio-camera-jpeg.md) |
| 安全读写板载 128 MiB SPI-NAND（与 Vibe Mode 共存） | `--recipe nand-store` | `app_types` + `app_store` | [references/board-storage-net-screen.md](references/board-storage-net-screen.md) |
| 继承 Vibe Mode 语言/亮度/震动 + 电量/马达/AI 键 | `--recipe board` | `app_types` + `app_board` | [references/board-storage-net-screen.md](references/board-storage-net-screen.md) |
| 继承 Vibe Mode Wi-Fi + 非阻塞扫描/入网/回滚/SNTP | `--recipe wifi` | `app_types` + `app_net` | [references/board-storage-net-screen.md](references/board-storage-net-screen.md) |
| 给任意 App 接入回调式 ESP-Iris 硬件 JPEG 截屏 | `--recipe screen` | `app_jpeg` + `app_screen` | [references/board-storage-net-screen.md](references/board-storage-net-screen.md) |
| CO5300 OLED + 触摸 GSP 显示适配 | `--recipe display` | `app_display` | [references/board-storage-net-screen.md](references/board-storage-net-screen.md) |
| 全部零 UI 平台服务（不含 USB） | `--recipe platform` | `app_types` + `app_store` + `app_board` + `app_net` + `app_jpeg` + `app_screen` + `app_display` | [references/board-storage-net-screen.md](references/board-storage-net-screen.md) |
| 全套零 UI 平台基础能力（含 USB + 编解码 + 板级） | `--recipe usb-platform` | 全部 Tier 0 + Tier 1 共 9 个组件 | 上述全部 3 份参考 |
| 纯 C RGB565 主机实时模拟器 / 全套 14 组件 | `--components app_ui` / `--recipe all` | 参考 `app_ui` + `tools/build_host.sh` + `tools/app_sim.py` | [references/ui-simulator-and-pitfalls.md](references/ui-simulator-and-pitfalls.md) |

---

## 3. 在其他项目中集成的 3 种开源复用方式

随本 Skill 附带的零外部依赖脚本 [scripts/export_components.py](scripts/export_components.py) 支持 **3 种开源集成模式**，并自动计算传递依赖闭包与精准 `PRIV_REQUIRES` / `sdkconfig.defaults`：

### 方式 A：通过 ESP-IDF Component Manager 直接引用 Git 仓库（零文件拷贝，推荐）

```bash
python3 <skill-dir>/scripts/export_components.py \
  --mode idf-yml \
  --git https://github.com/esp-mosaico/mosaico-idea-usb-host.git \
  --recipe usb-host
```

把输出的 `dependencies:` 片段粘贴到目标项目 `main/idf_component.yml`，ESP-IDF 构建时会自动拉取 `components/<name>` 及其注册表依赖。

### 方式 B：作为 Git Submodule + `EXTRA_COMPONENT_DIRS` 引入

```bash
python3 <skill-dir>/scripts/export_components.py \
  --mode cmake \
  --prefix deps/usb-host \
  --recipe usb-platform
```

将输出的 `EXTRA_COMPONENT_DIRS` 与 `PRIV_REQUIRES` 放入目标项目 `CMakeLists.txt`。

### 方式 C：Vendor 最小组件闭包到目标项目 `components/`

既可从本地已克隆仓库拷贝，也可直接指定 `--git` 在未克隆仓库时浅克隆导出：

```bash
# 查看全部组件与配方
python3 <skill-dir>/scripts/export_components.py --list

# 从本地仓库拷贝（若脚本位于仓库内会自动探测 components/；也可显式传 --source <repo>/components）
python3 <skill-dir>/scripts/export_components.py --recipe usb-host --target /path/to/target-project

# 仅安装了本 Skill、未克隆源码仓库时，直接从远端 Git 拉取最小闭包：
python3 <skill-dir>/scripts/export_components.py \
  --git https://github.com/esp-mosaico/mosaico-idea-usb-host.git \
  --recipe usb-platform \
  --target /path/to/target-project
```

---

## 4. 关键启动顺序与 `sdkconfig.defaults` 要点

1. **必备基础 Kconfig**（脚本会自动按所选组件输出完整片段）：
   - **PSRAM 任务栈**：`CONFIG_SPIRAM=y`、`CONFIG_FREERTOS_SUPPORT_STATIC_ALLOCATION=y`、`CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y`、`CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`。
   - **使用 `usbh`**：`CONFIG_FREERTOS_HZ=1000`、`CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM=y`、`CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE=4096`、`CONFIG_USB_HOST_HW_BUFFER_BIAS_BALANCED=y`、`CONFIG_USB_HOST_HUBS_SUPPORTED=y`、`CONFIG_UVC_CHECK_PAYLOAD_HEADER_EOH=n`、`CONFIG_UVC_CHECK_PAYLOAD_HEADER_ERR=n`、`CONFIG_FATFS_LFN_HEAP=y`、`CONFIG_FATFS_API_ENCODING_UTF_8=y`、`CONFIG_FATFS_CODEPAGE_936=y`。
   - **USB-C 切 Host 时的 Vibe Mode 防变砖保底**：关闭 `CONFIG_ESP_IRIS_TRANSPORT_USB` / `USB_SERIAL_JTAG`，保留 `CONFIG_ESP_IRIS_TRANSPORT_UART=y`、`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`、`CONFIG_ESP_MOSAICO_APP_AUTO_ACCEPT=y`、`CONFIG_FACTORY_RECOVERY_BOOT_GPIO=7`，应用早期调用 `iris_ota_support_start()`，设置页暴露 `iris_ota_support_enter_recovery()`。
   - **使用 `app_store`（NAND）**：`CONFIG_NAND_FLASH_ENABLE_BDL=y`、`CONFIG_LITTLEFS_OBJ_NAME_LEN=255`、`CONFIG_LITTLEFS_CACHE_SIZE=4096`、`CONFIG_LITTLEFS_LOOKAHEAD_SIZE=8192`、`CONFIG_LITTLEFS_MALLOC_STRATEGY_SPIRAM=y`。
2. **推荐 `app_main()` 装配顺序**（参考 `main/main.c`）：
   `esp_iris_boot_probe()` → `nvs_flash_init()`（只允许在异常时擦默认 `nvs`，**严禁擦 `sysmeta`**）→ `iris_ota_support_start()` → `app_net_start()` → 显示初始化 → `app_store_mount()` → 业务引擎（`app_pics`/`app_lib`/`app_cam`/`app_audio`）→ `app_board_init()` + `usbh_start()` → `app_screen_start(&screen_cfg)`。

---

## 5. 不可违反的核心工程红线

- **绝不改 `managed_components/`**：ESP32-S31 的 USB/UAC/MSC/UVC 适配全部通过 `components/usbh/cmake/` 编译期补丁与链接器 `--wrap` 实现；升级驱动版本时必须同步核对补丁与 `components/usbh/tests/`。
- **Core 1 PSRAM 栈任务红线**：`usbh` 与音频/相机 worker 栈位于 PSRAM，**禁止在 PSRAM 栈任务直接写 SPI Flash，禁止把栈上局部变量地址传给 DMA**。
- **零格式化挂载 `/nand` 与 `/usb`**：一律 `format_if_mount_failed=false`、`grow_on_mount=false`，私有文件隔离在 `/nand/<app_dir>/`，严禁触碰 `/nand/ideas/`。
- **Vibe Mode 偏好只读契约**：语言/震动/亮度存于 `sysmeta/vibe_prefs`（`u32`），Wi-Fi 存于 `sysmeta/shared`（字符串，密码读取出错≠开放网络）；`sysmeta` 仅允许 `NVS_READONLY`。
- **先跑离线原生测试再上板**：改动或移植后先执行 ASan/UBSan 离线回归，命令清单见 [references/ui-simulator-and-pitfalls.md](references/ui-simulator-and-pitfalls.md)。
