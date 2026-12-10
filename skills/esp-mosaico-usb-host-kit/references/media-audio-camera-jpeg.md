# 媒体与硬件加速组件指南（`app_jpeg` / `app_audio_codec` / `app_pics` / `app_cam` / `app_audio`）

> 源码位置：`components/{app_jpeg,app_audio_codec,app_pics,app_cam,app_audio}/`

---

## 1. `app_jpeg`（零 UI 依赖：ESP32-S31 硬件 JPEG + PPA 缩放镜像）

封装 ESP32-S31 硬件 JPEG 编解码器与 PPA（Pixel Processing Accelerator），按引擎自动加锁串行化，可直接被截屏、摄像头、相册等多个任务共享。

### 公共 API（`app_jpeg.h`）

- `app_jpeg_init()`：初始化硬件 JPEG 编解码器与 PPA（幂等，重复调用安全）。
- `app_jpeg_alloc(size, output, &allocated)` / `app_jpeg_alloc_decoded(size, &allocated)`：申请满足 S31 DMA/Cache-line 对齐要求的 PSRAM 缓冲（必须用它分配输出目标，避免手算对齐）。
- `app_jpeg_encode_rgb565(px, w, h, quality, full_chroma, out, cap, &size)`：小端 RGB565 编码为 JPEG；`full_chroma=true` 用 4:4:4（文字边缘锐利），`false` 用 4:2:2（体积更小）。
- `app_jpeg_info(jpg, len, &w, &h)`：解析基线 JPEG 实际分辨率。
- `app_jpeg_decode_rgb565(jpg, len, out, cap, &w, &h, &stride, &rows)`：硬件解码为 RGB565。**注意**：4:2:0 / 4:2:2 解码器会按 16 px 对齐填充，必须用返回的 `*stride` / `*rows` 作为物理行跨度，用 `*w` / `*h` 作为有效画面尺寸。
- `app_ppa_fit(src, src_stride, src_rows, bx, by, bw, bh, dst, dst_cap, dst_stride, dst_rows, dx, dy, scale, mirror)`：硬件缩放/裁剪/水平镜像（`scale` 步进 1/16，输出目标必须 Cache 对齐）。

### CMake 依赖

```cmake
PRIV_REQUIRES app_jpeg
```

---

## 2. `app_audio_codec`（零 UI / 零 USB 依赖：Ogg Opus / MP3 / WAV 文件编解码）

独立的音频文件编解码组件，与 USB、I2S、UI 完全解耦，适合在独立 I/O worker 任务中调用（**切勿在实时混音回调中调用**）。

### 支持格式与性能边界

| 格式 | 方向 | 规格与约束 |
| --- | --- | --- |
| `.opus` | 录制 | 标准 Ogg Opus，16 kHz 单声道 PCM16 输入，24 kbps，20 ms 帧，complexity 0 |
| `.opus` / `.ogg` | 播放 | Ogg Opus mapping family 0，单/双声道，48 kHz PCM16 输出（单逻辑流，包 ≤16 KiB） |
| `.mp3` | 播放 | Espressif 官方 `esp_audio_codec` 解码器，单/双声道 PCM16 输出 |
| `.wav` | 播放 | PCM16，单/双声道，8–96 kHz；自动截断畸形流式 WAV 头到实际文件长度 |

### 公共 API（`app_audio_codec.h`）

- 编码：`app_audio_encoder_open(file, &enc)` → `app_audio_encoder_write(enc, pcm, samples)` → `app_audio_encoder_close(enc)`（自动刷尾帧 + 写 Ogg EOS；**绝不调用 `fclose(file)`**，即使失败也会释放 `enc`）。
- 解码：`app_audio_decoder_open(file, filename, &dec, &info)` → 循环 `app_audio_decoder_read(dec, pcm, cap_bytes, &got)`（`ESP_OK` 且 `*got == 0` 为 EOF）→ `app_audio_decoder_close(dec)`（须在 `fclose(file)` 前关闭）。
- 元数据：`app_audio_file_info(file, filename, &info)`（不解码即读采样率/声道/时长，自动保存并恢复 `FILE *` 偏移；MP3 无时长索引时 `duration_ms == 0`）。

**栈要求**：依赖 `espressif/esp_audio_codec 2.5.0` 与 `media_lib_sal 1.0.2`，调用方 I/O worker 任务建议分配 **48 KiB PSRAM 栈**。

---

## 3. `app_pics`（异步 PSRAM 图像解码缓存 + PPA 适配缩放）

> 源码：`components/app_pics/app_pics.c`

解决渲染线程绝对不能阻塞在文件读/JPEG 解码上的问题：
- 渲染线程调用 `app_pics_paint(path, g, rect)`：若命中 4 MiB / 24 槽位 PSRAM LRU 缓存则直接绘制；否则立即绘制占位色并异步入队，后台 worker 解码完递增 `app_pics_gen()` 触发重绘。
- 对 `/usb` 路径自动包裹 `usbh_drive_begin()` / `usbh_drive_end()`，防止拔 U 盘时读崩溃。
- 导出 `app_pics_fit()`：结合 `app_ppa_fit()` 提供“居中裁切（cover）”或“黑边自适应（letterbox）”缩放，被 `app_cam` 复用。
- 若目标项目不用 `app_ui`，仅拷贝 `app_pics_fit()` 与 LRU worker 模式，替换绘制回调即可。

---

## 4. `app_cam`（UVC 摄像头预览 + 拍照 + 延时摄影流水线）

> 源码：`components/app_cam/app_cam.c`

展示如何安全消费 `usbh_camera` 的经典参考实现：
- **单槽最新帧信箱（Mailbox）**：USB 回调只覆写最新待解码帧，被挤掉的旧帧立即调用 `usbh_cam_frame_return()` 归还，保证画面零积压且内存有界。
- **双格式兼容**：MJPEG 自动注入标准 DHT 表（解决部分免驱摄像头省略 Huffman 表导致硬件 JPEG 解码失败的经典问题）；YUY2 走软件转 RGB565，拍照时再走 `app_jpeg_encode_rgb565()` 存盘。
- **双缓冲预览**：后台 worker 解码 + `app_pics_fit()` 缩放到 `view[back]` 后原子翻页给 UI，渲染线程零等待。
- **Stop 同步与退路**：`usbh_cam_stop()` 与信箱通过互斥与代际计数协调，杜绝“停流后延迟归还或漏还借用帧”的竞态。

---

## 5. `app_audio`（48 kHz 实时混音器 + ES8311/UAC1 路由 + YIN 调音 + 录音/播放）

> 源码：`components/app_audio/app_audio.c`

ESP32-S31 上完整实时音频引擎的架构样板，关键设计点可直接借鉴：
1. **双线程严格分离（绝不在音频实时线程做文件 I/O）**：
   - **实时音频任务（48 kHz / 10 ms = 480 frames）**：负责 ES8311 I2S 与 USB UAC1 麦克风/喇叭动态切换、8 复音合成器（带线性插值正弦查找表）、鼓机、UI 提示音、监听、输入电平/波形统计、以及从无锁/有界环形缓冲读写 PCM。
   - **低优先级 I/O Worker 任务（48 KiB PSRAM 栈）**：独占所有 `/nand/usb_host/rec/` 与 `/usb/` 文件打开/关闭、`app_audio_codec` 编解码、以及有界分块 CRC32 音频导入（`AUI1` 协议，30 s 空闲自动清理临时文件）。
2. **YIN 音高检测与无竞态快照**：
   - 16 kHz 抽取缓冲供 YIN 调音器与录音共用；`app_audio_yin_diag()` 演示了如何通过原子状态机安全冻结一帧 `float32` 窗口供远程诊断，而不破坏实时音频采集。
3. **无循环依赖**：
   - 播放 U 盘音频直接调用 `usbh_drive_path()` + `usbh_drive_begin()/end()`，不再依赖 `app_lib`。
4. **配套离线回归测试**：
   - `tools/tests/test_sine_interpolation.py`（线性插值精度 + 溢出检查）
   - `tools/tests/test_wav_read.py --case all` & `--case playback-identity`（WAV/AUD1 诊断、锁序、路径身份）
   - `tools/tests/test_audio_capture_tuner.py` & `tools/tests/test_yin_capture.py`（YIN 捕获与并发状态机）
