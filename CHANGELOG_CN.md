# 更新日志

* [English Version](./CHANGELOG.md)

本文档记录 **ESP-Mosaico USB 主机** 的全部重要版本变更。

## [0.1.0] - 2026-12-10

### 新增功能

- **面向 ESP-Mosaico（`esp32s31`）的 18 合 1 USB 主机应用**：
  - **USB 键盘**：打字机（板载 NAND 笔记）、18 键字母钢琴与八度切换、全局方向键导航及 Wi-Fi 密码输入。
  - **USB 鼠标**：5 色画板（支持导出 JPEG 至相册）与全系统光标及滚轮交互。
  - **HID 与 XInput 游戏手柄**：《彗星》全屏街机游戏（带碰撞震动反馈）及按键、双摇杆、LT/RT 扳机与马达实时测试仪。
  - **UVC 摄像头**：硬件加速 MJPEG 与 YUY2 实时取景、全屏镜子、2/5/10/30/60 秒定时延时摄影与板载相册。
  - **USB MIDI**：标准 USB MIDI 1.0 8 复音合成器（正弦、方波、锯齿、三角 4 波形）。
  - **UAC1 音频**：16 kHz Ogg Opus 录音机、48 kHz 实时耳返监听、YIN 六弦吉他调音器（`E2`-`E4`）及 MP3/WAV/Ogg Opus 回放。
  - **U 盘（MSC）**：支持 FAT/FAT32/exFAT 与中文长文件名的目录浏览器、图片与 UTF-8 文本查看、16 KiB 分块热拔插安全播歌，以及一键备份至 `USB_HOST/`。
  - **USB 设备检查器**：实时展示 VID:PID、厂商名、总线速率、多级 Hub 拓扑、单设备及总线 500 mA 电流预算、原始 HID/MIDI 输入与明确的不兼容诊断原因。
- **14 个无环 ESP-IDF 组件（`components/`）**：严格分层、提供 C++ 兼容头文件（`extern "C"`）与标准 `idf_component.yml`，Tier 0 / Tier 1 组件零 UI 依赖。
- **开源 Agent Skill（`skills/esp-mosaico-usb-host-kit`）**：支持以 `idf_component.yml`、`EXTRA_COMPONENT_DIRS` 或最小闭包导出在跨项目中复用组件。
- **与 Vibe Mode 安全共存**：只读继承 `sysmeta/vibe_prefs` 与 `sysmeta/shared` Wi-Fi 凭据，用户数据隔离在 `/nand/usb_host/`，提供应用内与按住 AI 键开机两条返回通道。

### 验证记录

- **ESP32-S31 固件与升级包**：16 MiB 生产配置零警告构建通过，`.irisfw` 升级包通过 Recovery ABI 2 / layout 5 及完整数据分区校验。
- **22 套原生单元测试与宿主机模拟器**：HID 描述符解析（含 ASan + UBSan）、UVC/UAC/HCD CTD/MSC、YIN 调音器、磁盘探针、56 项串口守卫测试与 Skill 导出脚本全部通过；双语 80 帧模拟器实现 0 溢出、0 局部刷新残留。
- **ESP-Mosaico 真机验收**：实机烧录核验 ELF SHA-256 一致、15 个 FreeRTOS 任务栈水位健康、真实麦克风录音 -> Ogg Opus 落盘 -> 回放 -> 删除闭环通过、480×480 实机截屏无异常，全程 `crash_count=0`。
