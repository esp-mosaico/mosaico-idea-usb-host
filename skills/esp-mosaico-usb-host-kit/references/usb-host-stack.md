# USB Host 组件深度指南（`usbh` + `app_types`）

> 源码位置：`components/usbh/`、`components/app_types/`

## 1. 组件职责与公共头文件

`usbh` 独占 ESP32-S31 的单个 USB Host 控制器（boot 生命周期单例），支持 **HID 键鼠/手柄/媒体键/旋钮、XInput 手柄、USB MIDI、UVC MJPEG/YUY2 摄像头、UAC1 麦克风/喇叭、FAT32 U 盘（MSC）与多级 Hub**。它**零依赖 UI、显示、网络与音频引擎**。

| 头文件 | 暴露能力 | 关键约束 |
| --- | --- | --- |
| `usbh_core.h` | `usbh_start(&cfg)`、`usbh_snapshot(&snap)`、`usbh_bus_name()` | 启动一次不可 stop/deinit；回调在 USB 任务中并发触发，严禁阻塞/写 Flash/发控制传输 |
| `usbh_hid.h` | `usbh_rumble(addr, strength, ms)`、`usbh_kbd_leds(addr, leds)` | 异步最佳努力下发，可能与拔出竞争 |
| `usbh_camera.h` | `usbh_cam_info()`、`usbh_cam_start(idx, cb, ctx)`、`usbh_cam_stop()`、`usbh_cam_frame_return(token)` | 单流单 owner；**借用帧机制** |
| `usbh_audio.h` | `usbh_audio_info()`、`usbh_spk_{open,write,volume,close}`、`usbh_mic_{open,read,close}` | 仅 UAC1；收发各单 owner；16-bit 交错 PCM |
| `usbh_msc.h` | `USBH_DRIVE_PATH` (`"/usb"`)、`usbh_drive_info()`、`usbh_drive_begin()`、`usbh_drive_end()`、`usbh_drive_path()` | 递归护栏，**`begin`/`end` 必须成对调用（哪怕返回 `false`）** |
| `hid_parse.h` | 纯 C HID Report Descriptor 解析器 | 零 IDF 依赖，可在宿主机直接单测 |
| `usbh_pcm_diag.h` | 可选开发者音频传输诊断 | 正常业务无需调用 |

聚合头文件 `usbh.h` 包含以上全部接口。

---

## 2. 最小接入代码模式

### 2.1 CMake 接入

拷贝 `components/app_types` 和 `components/usbh`（包含其 `cmake/`、`tools/`、`idf_component.yml`），然后在消费组件中：

```cmake
idf_component_register(
    SRCS "app_usb.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES usbh app_types)
```

### 2.2 启动与接收输入事件（HID / XInput / MIDI）

```c
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "usbh_core.h"

static QueueHandle_t s_input_q;

static void on_usb_input(const app_input_t *ev, void *ctx)
{
    /* ev 为借用指针，返回即失效；无阻塞拷贝入队，满则丢弃 */
    xQueueSend((QueueHandle_t)ctx, ev, 0);
}

esp_err_t app_usb_init(void)
{
    /* 若板子需要手动打开 VBUS 升压供电，必须先于 usbh_start() 完成 */
    s_input_q = xQueueCreate(32, sizeof(app_input_t));
    if (!s_input_q) return ESP_ERR_NO_MEM;
    const usbh_config_t cfg = {.on_input = on_usb_input, .ctx = s_input_q};
    return usbh_start(&cfg);
}
```

- `app_input_t.kind` 区分 `PI_KEY` / `PI_MOUSE` / `PI_PAD` / `PI_MEDIA` / `PI_MIDI` / `PI_DIAL`。
- `usbh_snapshot(&snap)` **只覆写** `bus`、`ndev`、`dev[]`、`dev_gen`、`overcurrent`，不会清零 `app_snapshot_t` 中其他字段。
- 设备不支持时会把原因精确写入 `dev[i].reason`（`PDR_UAC2`、`PDR_NO_MJPEG`、`PDR_FS_ONLY`、`PDR_FILESYSTEM`、`PDR_CLASS`、`PDR_POWER`、`PDR_DRIVER`），可直接映射给 UI 提示用户。

### 2.3 UVC 摄像头：借用帧（Loan）零拷贝模式

```c
static bool on_cam_frame(const usbh_frame_t *frame, void *ctx)
{
    /* 若不保留，直接 return false 立即归还驱动缓冲 */
    /* 若要交给后台解码任务：无阻塞复制结构体 *frame 到信箱；成功才 return true */
    if (mailbox_try_post(frame)) {
        return true; /* 承诺后台任务后续对 frame->token 精确调用一次 usbh_cam_frame_return() */
    }
    return false;
}
```

**严禁踩坑**：
- 哪怕摄像头物理拔出或已调用 `usbh_cam_stop()`，所有已 `return true` 的 `token` **仍必须归还一次**（且不可归还两次），否则旧流 teardown 挂死，后续 `usbh_cam_start()` 持续返回 `ESP_ERR_INVALID_STATE`。
- 完整安全邮箱与 stop 同步范式见 `components/app_cam/app_cam.c`。

### 2.4 UAC1 音频：单向单 Owner 与超时语义

```c
uint32_t rate = 0;
uint8_t ch = 0;
if (usbh_spk_open(48000, &rate, &ch) == ESP_OK) {
    /* 按返回的实际 rate 和 ch 送 16-bit 交错 PCM 整帧（内部不重采样，24/32-bit 线格式自动转换） */
    usbh_spk_write(pcm, frames * sizeof(int16_t) * ch, 20);
    usbh_spk_close();
}
```

- 采样率协商顺序：`请求采样率 → 48000 → 44100 → 32000 → 24000 → 16000 → 8000`（优先级表，非最近邻重采样）。
- `usbh_spk_write()` 失败时可能已有前缀写入环形缓冲，不要无脑整块重试；`usbh_mic_read()` 需同时检查返回值和 `*got`。
- `usbh_spk_open()` / `close()` 可能阻塞在 USB 控制传输，禁止在中断、USB 回调或渲染线程调用。

### 2.5 U 盘（MSC FAT32）：递归护栏模式

```c
char path[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH)];
usbh_drive_path("DCIM/photo.jpg", path, sizeof(path));
if (usbh_drive_begin()) {
    FILE *f = fopen(path, "rb");
    if (f) {
        /* 保持读写简短，并在同一个 begin/end 内关闭文件 */
        fclose(f);
    }
}
usbh_drive_end(); /* 无论 begin 返回 true 还是 false，同任务都必须调用一次 end */
```

- 绝不可在持有 `usbh_drive_begin()` 期间等待另一个任务或等待 USB 事件（会阻塞拔盘时的 VFS 卸载导致死锁）。

---

## 3. ESP32-S31 专属硬件限制与编译期补丁机制（极重要）

`components/usbh` 解决了一系列 ESP32-S31 真机踩坑，全部通过**非侵入式 CMake 补丁与链接器 `--wrap`** 生效（从不改 `managed_components/`）：

1. **S31 无 Transaction Translator（无拆包引擎）**：
   - 高速 Root Hub 下插全速/低速子设备时，硬件无法做 Split Transaction。`usbh_core.c` 监测到该拓扑后会自动将整条总线降速重启为 Full-Speed（`PB_FULL` / `PDR_FS_ONLY`）。
2. **S31 DWC2 等时传输 CTD 溢出修复（`cmake/hcd_ctd_pin.cmake` + `usbh_ctd.c`）**：
   - 通过 `-Wl,--wrap=usb_dwc_hal_chan_activate` 修正 S31 上高速等时端点（UAC/UVC）的通道激活时序，避免高频等时包卡死。
3. **UAC 清理、高速帧调度与提交顺序补丁（`cmake/uac_open_fix.cmake` + `tools/patch_uac_{cleanup,hs}.py`）**：
   - 编译期对 `espressif__usb_host_uac` 生成本地修补副本，解决高速 UAC1 音频断音、submit 顺序竞态以及拔盘清理泄漏。
4. **MSC 30 秒 Bulk 超时补丁（`cmake/msc_bulk_timeout.cmake` + `tools/patch_msc_bulk_timeout.py`）**：
   - 廉价 U 盘 NAND GC / 写回常超过 10 秒，官方 MSC 1.3.0 默认 5 秒取消会丢失仍在途的 CSW 状态导致总线假死；补丁仅将 Bulk 传输（含 CSW）放宽至 30 秒，控制传输与 ready 重试保持 5 秒。
5. **UVC Bulk 兼容适配（`usbh_uvc_bulk.c`）**：
   - 通过 `-Wl,--wrap=bulk_transfer_callback` 与 `-Wl,--wrap=uvc_host_stream_control_probe` 适配 `espressif__usb_host_uvc 2.6.0` 私有流 ABI，兼容 Bulk 传输摄像头。
   - **升级警告**：`components/usbh/idf_component.yml` 精确锁定驱动版本；任何依赖升级都必须同步核对上述补丁与私有 ABI。

---

## 4. 必配 `sdkconfig.defaults` 清单

```ini
# USB 类驱动以 1 ms 节拍轮询
CONFIG_FREERTOS_HZ=1000
# Hub 支持（含多级）
CONFIG_USB_HOST_HUBS_SUPPORTED=y
CONFIG_USB_HOST_HUB_MULTI_LEVEL=y
# 复合摄像头/声卡配置描述符常超 1 KiB
CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE=4096
# 关键！Balanced FIFO 才能同时容下高速 U 盘 512B Bulk OUT 与 UVC IN
CONFIG_USB_HOST_HW_BUFFER_BIAS_BALANCED=y
# S31 USB DMA 可直达 PSRAM，把内部 DMA RAM 留给显示屏 SPI
CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM=y
# 许多市售摄像头 EOH/ERR 位不规范，严格校验会丢好帧
CONFIG_UVC_CHECK_PAYLOAD_HEADER_EOH=n
CONFIG_UVC_CHECK_PAYLOAD_HEADER_ERR=n
# U 盘长文件名与中文 GBK/UTF-8 兼容
CONFIG_FATFS_LFN_HEAP=y
CONFIG_FATFS_MAX_LFN=255
CONFIG_FATFS_API_ENCODING_UTF_8=y
CONFIG_FATFS_CODEPAGE_936=y
```

---

## 5. 离线原生自测命令

在修改或复用 `usbh` 后，在仓库根目录运行以下全套无硬件测试（均启用 ASan/UBSan）：

```bash
python3 components/usbh/tests/composite_reason_test.py
python3 components/usbh/tests/msc_state_test.py
python3 components/usbh/tests/msc_timeout_test.py
bash    components/usbh/tests/uvc_bulk_test.sh
python3 components/usbh/tests/uvc_lifecycle_test.py
python3 components/usbh/tests/vendor_teardown_test.py
python3 tools/test_uac_cleanup.py
python3 tools/test_uac_hs.py
python3 tools/test_uac_stream.py
python3 tools/test_txpcm.py
python3 tools/tests/test_uac_submit_order.py
python3 tools/tests/test_hcd_ctd.py
```
