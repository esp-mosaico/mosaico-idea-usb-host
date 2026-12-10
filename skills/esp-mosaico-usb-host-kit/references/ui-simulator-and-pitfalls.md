# 纯 C UI 主机模拟器、媒体库与 ESP32-S31 避坑清单

> 源码位置：`components/{app_ui,app_lib}/`、`tools/`、`design/`

---

## 1. 纯 C RGB565 UI + 宿主机零硬件模拟器范式（`app_ui`）

如果新项目需要**极低内存占用、无 LVGL 重依赖、且能在 macOS/Linux 上毫秒级跑自动化 UI 回归**，直接借鉴 `app_ui` 的平台倒置架构：

1. **单向平台抽象表（`app_platform_t`）**：
   - `components/app_ui` **只依赖 `app_types`**，不 `#include` 任何 ESP-IDF/FreeRTOS/BSP 头文件。
   - 所有硬件/系统动作（`snapshot`、`haptic`、`enter_vibe`、`wifi_*`、`media_*`、`cam_*`、`audio_*`）全部通过 `app_platform_t` 函数指针表注入。
   - 渲染输出直接写入调用方传入的 480×480 RGB565 缓冲并返回脏矩形 `prect_t`（供真机 `esp_gsp_canvas_invalidate_dirty()` 局部刷屏）。
2. **宿主机共享库与自动化检查**：
   - `components/app_ui/host/preview_lib.c` + `components/app_ui/src/app_fake.c` 提供完整的假设备/假音频/假文件后端，通过 `tools/build_host.sh` 编译为 `build-host/libapp_preview.dylib`（或 `.so`）。
   - `tools/app_sim.py` 通过 `ctypes` 驱动同一份 C UI 代码，可在无板子情况下自动校验**双语全页面遍历、音频状态机、80 帧渲染零裁剪/零文字溢出**：
     ```bash
     bash tools/build_host.sh
     python3 tools/app_sim.py walk --lang both
     python3 tools/app_sim.py audio --lang both
     python3 tools/app_sim.py frames --lang both --strict
     ```
3. **资产与字库生成流水线**：
   - 双语字符串（`design/strings.json`）、点阵图标（`design/glyphs.json`）与子集字库由 `tools/gen_ui.py` 生成到 `components/app_ui/generated/`。
   - **注意**：`ui/fonts/NotoSansSC-Plug{Regular,Medium}.otf` 经 `design/subset_cjk.py` 裁剪，**仅保留了源码中出现过的汉字与中文标点（不含 ASCII）**；给 `mosaico-ideas` 设备展示卡（`device/zh-CN/`）生成 MIFF 字体时，必须另行生成包含 ASCII + 展示文案汉字的 OFL 字体，不可直接套用该子集。

---

## 2. `app_lib`：NAND 媒体库 + U 盘浏览/拷贝/诊断工作线程

> 源码：`components/app_lib/`

展示如何把本地 `/nand` 与可热插拔 `/usb` 统一封装进单个低优先级后台任务：
- 目录扫描过滤超长文件名（防止后续 `open` 截断失败），排序为“目录优先 + 忽略大小写名称”，并按 `stat` 缓存减少重复访问。
- 文本预览自动做 UTF-8 清洗（`clean_utf8()`，容忍 GBK/Latin-1 字节并剥离 `\r`）。
- 导出旧版流式 WAV 到 U 盘时自动修补 RIFF/data 头长度；复制 `.opus`/`.mp3` 原样拷贝。
- `app_lib_drive_probe()` 提供有界只读哈希（`drive_hash`，≤2 MiB）和独占建文件→写→`fsync`→重开校验→清理的磁盘时序压测（`drive_probe`，绝不覆盖已有同名文件），配套原生测试 `tools/tests/test_drive_probe.py`。

---

## 3. USB Host 应用与 Vibe Mode / Ideas 发布共存铁律

当应用接管了 ESP-Mosaico 的 USB-C 口做 USB Host 时，插电脑不再枚举为 ESP-Iris 串口/USB 设备，**必须做好以下 5 项防“变砖”与上架保障**：

1. **保留 UART0 控制链路**：关闭 `CONFIG_ESP_IRIS_TRANSPORT_USB` / `USB_SERIAL_JTAG`，开启 `CONFIG_ESP_IRIS_TRANSPORT_UART=y`（`UART0` TX59/RX58）。
2. **早启动 Recovery 支持 + 自动确认健康**：
   - `app_main()` 在显示与 USB 初始化之前就调用 `iris_ota_support_start()`。
   - 保持 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` 与 `CONFIG_ESP_MOSAICO_APP_AUTO_ACCEPT=y`（默认 3000 ms 自动 `esp_iris_mark_healthy()`，避免用户从 Vibe Mode 商店离线安装后因无 USB Iris 应答而误回滚）。
   - 保持 `CONFIG_FACTORY_RECOVERY_BOOT_GPIO=7`（开机按住 AI 键强制进 Vibe Mode）。
3. **应用内提供返回 Vibe Mode 入口**：在设置页调用 `iris_ota_support_enter_recovery()`，并在商店 `website/README.md` 首屏明确写出两条退回方式（设置页按钮 + 按住 AI 键开机）。
4. **Bootloader 24 KiB 槽位红线**：在 `CMakeLists.txt` 中**必须在 `include("${MOSAICO_PROJECT_CMAKE}")` 之后**追加 `sdkconfig.application.defaults`（含 `CONFIG_BOOTLOADER_LOG_LEVEL_NONE=y`），否则 ESP32-S31 Bootloader 极易超 24 KiB（`0x6000`）溢出。
5. **分区表 ABI 2 / layout 5**：不可改动 `0x8000`–`0x20FFFF` 的系统前缀（`otadata`、`phy_init`、`sysmeta`、`vibe_mode`、`coredump`、`nvs`）；`main_app` 从 `0x210000` 开始，所有应用自定义数据分区（如 `ui_apps`）都必须打包进 `.irisfw`。

---

## 4. 常见 ESP32-S31 踩坑速查表

| 现象 | 根因 | 正确修法 |
| --- | --- | --- |
| 高速 U 盘插入后报错或无法写 | USB FIFO 偏置为 IN，放不下 512B Bulk OUT | 设 `CONFIG_USB_HOST_HW_BUFFER_BIAS_BALANCED=y` |
| 廉价 U 盘写入大文件后总线假死 | NAND GC 耗时 >5 s，默认 MSC 5 s 超时丢 CSW | 保留 `components/usbh/cmake/msc_bulk_timeout.cmake`（30 s Bulk 超时） |
| 高速 Hub 接键鼠无反应 | S31 DWC2 无 Transaction Translator | 由 `usbh_core.c` 自动切 Full-Speed 重启总线 |
| 摄像头能打开但全绿/全花或疯狂丢帧 | 摄像头未带 MJPEG DHT 表，或 EOH/ERR 标志不规范 | 设 `CONFIG_UVC_CHECK_PAYLOAD_HEADER_{EOH,ERR}=n`，MJPEG 缺 DHT 时注入标准表（见 `app_cam.c`） |
| 停用摄像头后再次打开一直 `ESP_ERR_INVALID_STATE` | 有借用帧 `token` 未调 `usbh_cam_frame_return()` | 即使 stop/拔出也必须归还每个 `return true` 的 `token` 恰好一次 |
| 切入应用后 Vibe Mode 语言/亮度/震动失效 | 误用 `mosaico_shared_get()` 查 `shared` 字符串 | 改用 `NVS_READONLY` 读 `sysmeta` / `vibe_prefs` 的 `u32` 键（见 `app_board.c`） |
| PSRAM 栈任务里直接写 NVS/Flash 触发 Cache 崩溃 | Core 1 USB/音频任务栈在 PSRAM | 严禁在 PSRAM 栈任务写 Flash，且禁止把栈指针交给 DMA |

---

## 5. 全量离线回归验证命令清单

在仓库根目录运行以下全部检查（无硬件依赖，全部带 ASan/UBSan）：

```bash
# 1. ESP32-S31 固件 + System Update Bundle 构建（传入你的 ESP-IDF / Vibe 工作区路径）
ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe APP_IRIS_PYTHON="$(which python3)" bash tools/build.sh

# 2. 主机 UI 模拟器 + 双语 80 帧严格渲染校验
bash tools/build_host.sh
python3 tools/app_sim.py walk --lang both
python3 tools/app_sim.py audio --lang both
python3 tools/app_sim.py frames --lang both --strict

# 3. USB Host 组件全套原生单测
python3 components/usbh/tests/composite_reason_test.py
python3 components/usbh/tests/msc_state_test.py
python3 components/usbh/tests/msc_timeout_test.py
bash    components/usbh/tests/uvc_bulk_test.sh
python3 components/usbh/tests/uvc_lifecycle_test.py
python3 components/usbh/tests/vendor_teardown_test.py
cc -std=c11 -Wall -Wextra -Werror -Icomponents/usbh/include -Icomponents/app_types/include \
   components/usbh/hid_parse.c tools/hid_parse_test.c -o build-host/hid_parse_test && ./build-host/hid_parse_test

# 4. UAC / HCD CTD / 音频引擎 / 媒体库 / 串口 Gateway 守卫测试
python3 tools/test_uac_cleanup.py
python3 tools/test_uac_hs.py
python3 tools/test_uac_stream.py
python3 tools/test_txpcm.py
python3 tools/tests/test_uac_submit_order.py
python3 tools/tests/test_hcd_ctd.py
python3 tools/tests/test_sine_interpolation.py
python3 tools/tests/test_wav_read.py --case all
python3 tools/tests/test_wav_read.py --case playback-identity
python3 tools/tests/test_audio_capture_tuner.py
python3 tools/tests/test_yin_capture.py
python3 tools/tests/test_drive_probe.py
python3 tools/tests/test_gateway_serial_safe.py
python3 tools/tests/test_gateway_serial_screen_safe.py
python3 tools/tests/test_gateway_serial_screen_snapshot_safe.py
```
