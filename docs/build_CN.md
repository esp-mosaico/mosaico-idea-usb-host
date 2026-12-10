# 构建、烧录与测试指南

* [English Version](./build.md)

## 依赖仓库准备

本 ESP-IDF 工程面向 **ESP-Mosaico**（`esp32s31`，16 MiB Flash），构建时只读引用两份上游仓库：

1. **固定版本 ESP-IDF**（`master` 分支提交 `7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe`）：
   ```sh
   git clone https://github.com/espressif/esp-idf "$HOME/.espressif/esp-idf-pinned-7b9"
   git -C "$HOME/.espressif/esp-idf-pinned-7b9" checkout 7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe
   git -C "$HOME/.espressif/esp-idf-pinned-7b9" submodule update --init --recursive
   "$HOME/.espressif/esp-idf-pinned-7b9/install.sh" esp32s31
   ```
2. **ESP-Mosaico Vibe 工作区**（提供 `esp-mosaico-bsp`、`esp_iris`、Recovery 组件与 `mosaico.py`）：
   ```sh
   git clone --recursive https://github.com/esp-mosaico/esp-mosaico-vibe /path/to/esp-mosaico-vibe
   export ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe
   ```

## 编译固件

### 直接使用 `idf.py`

```sh
source "$HOME/.espressif/esp-idf-pinned-7b9/export.sh"
export ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe

idf.py set-target esp32s31
idf.py build
```

### 使用 `tools/build.sh`（可选同步打包 `.irisfw`）

```sh
export ESP_MOSAICO_VIBE=/path/to/esp-mosaico-vibe
# 可选：设置 APP_IRIS_PYTHON 后会同时生成 build/usb_host-system-update.irisfw
bash tools/build.sh
```

`tools/build.sh` 会自动校验固定 ESP-IDF 提交、编译 `build/usb_host.bin` 与 `build/ui_apps.bin`，并输出 ELF SHA-256。

## 烧录至 ESP-Mosaico

### 推荐方式：通过 Vibe Mode 更新（`mosaico.py`）

将设备切入 **Vibe Mode**（按住 **AI** 键开机，或在运行中的 USB 主机内选择 **设置 -> Vibe Mode**），用 USB-C 数据线连接电脑后执行：

```sh
python3 "$ESP_MOSAICO_VIBE/submodule/esp-mosaico-utils/mosaico-tools/mosaico.py" \
  --workspace "$ESP_MOSAICO_VIBE" \
  iris system-update --project .
```

### 直接烧录（ROM Download Mode）

针对空白开发板或底层恢复，可直接使用 ESP-IDF 烧录（已自动包含 `ui_apps.bin` 分区）：

```sh
idf.py -p SERIAL_PORT flash monitor
```

运行 USB 主机期间，板载 USB-C 接口工作在 Host 模式，电脑不会识别到串口或 ESP-Iris 设备；重新通过 USB-C 烧录前请先返回 **Vibe Mode**。

## 宿主机界面模拟器（无需硬件）

在 macOS 或 Linux 上编译并运行本地 480×480 RGB565 模拟器（需 `cc`、Python 3.10+、Pillow、NumPy）：

```sh
bash tools/build_host.sh

# 启动交互式浏览器预览，支持虚拟外设插拔（http://127.0.0.1:8791/）
python3 tools/app_sim.py serve

# 自动化全页巡检、局部刷新一致性与中英文溢出检查
python3 tools/app_sim.py walk --lang both
python3 tools/app_sim.py audio --lang both
python3 tools/app_sim.py frames --lang both --strict
```

## 离线原生单元测试

以下全部 C / Python 测试均可在无硬件条件下离线运行：

```sh
# USB Host 类驱动与 HCD 测试
python3 tools/test_uac_hs.py
python3 tools/test_uac_stream.py
python3 tools/test_uac_cleanup.py
python3 tools/test_txpcm.py
python3 tools/tests/test_uac_submit_order.py
python3 tools/tests/test_hcd_ctd.py

# 音频、YIN 调音器、WAV 与存储探针测试
python3 tools/tests/test_wav_read.py
python3 tools/tests/test_yin_capture.py
python3 tools/tests/test_audio_capture_tuner.py
python3 tools/tests/test_sine_interpolation.py
python3 tools/tests/test_drive_probe.py

# 串口网关守卫测试
python3 tools/tests/test_gateway_serial_safe.py
python3 tools/tests/test_gateway_serial_screen_safe.py
python3 tools/tests/test_gateway_serial_screen_snapshot_safe.py
```

`components/usbh/tests/` 下的 USB Host C 单元测试说明见 [`components/usbh/tests/README.md`](../components/usbh/tests/README.md)。
