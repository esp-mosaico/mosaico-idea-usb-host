# ESP-Mosaico USB 主机 0.1.0 发布说明

欢迎使用 **ESP-Mosaico USB 主机** 首个开源版本。

## 主要功能

- **7 类 USB 外设 × 18 款内置微应用**：支持 USB 键盘（打字机、键盘钢琴、全局导航）、鼠标（5 色画板、全局指针）、HID 与 XInput 游戏手柄（彗星街机、全功能手柄测试）、USB MIDI 键盘（4 波形 8 复音合成器）、UVC 摄像头（硬件加速 MJPEG 与 YUY2 相机、全屏镜子、2 至 60 秒延时摄影）、UAC1 麦克风与耳机（Ogg Opus 录音、48 kHz 实时监听、YIN 六弦吉他调音器、MP3/WAV/Opus 播放）以及 FAT/FAT32/exFAT U 盘（文件浏览、音频播放、一键备份导出），内置随身 USB 总线与功耗检查器。
- **多级 USB Hub 与明确的不兼容诊断**：接入集线器时自动切为全速以兼容低/全速外设；遇到纯 UAC2、无 MJPEG/YUY2 视频流、非 FAT 文件系统或超 500 mA 功耗设备时给出清晰提示。
- **稳定的媒体与存储引擎**：U 盘播歌采用 16 KiB 分块安全流读取，热拔插不死机且绝不自动格式化 U 盘；图像预览与缩放使用 ESP32-S31 硬件 JPEG 与 PPA 加速。
- **与 Vibe Mode 安全共存**：只读继承语言、亮度、触觉与 Wi-Fi 配置，用户文件隔离保存在 `/nand/usb_host/`，支持应用内与按住 AI 键开机两种方式随时返回 Vibe Mode。
- **模块化开源**：以 Apache-2.0 协议开源至 [esp-mosaico/mosaico-idea-usb-host](https://github.com/esp-mosaico/mosaico-idea-usb-host)，拆分为 14 个无环 ESP-IDF 组件并附带跨项目 Agent Skill。

## 已完成验证

- **固件构建与打包校验**：ESP32-S31 16 MiB 生产配置零警告构建通过，`.irisfw` 升级包通过 Recovery ABI 2 / layout 5 及数据分区完整性校验。
- **离线单元测试与模拟器**：22 套原生 C/Python 单元测试（含 ASan + UBSan）与双语 80 帧宿主机模拟器全部通过（0 文字溢出、0 局部刷新残留）。
- **真机端到端验收**：ESP32-S31 实机验证 ELF SHA-256 一致、15 个 FreeRTOS 任务栈水位健康、真实麦克风录音至 Ogg Opus 落盘、回放与删除闭环正常，全程零崩溃。
