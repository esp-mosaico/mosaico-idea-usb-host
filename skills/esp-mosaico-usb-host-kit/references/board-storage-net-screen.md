# 板级、存储、网络与截屏基础组件（全部零 UI 依赖）

> 以下 5 个组件均处于 **Tier 1**，**不依赖 `app_ui` 也不依赖 `usbh`**，任何 ESP-Mosaico 应用（游戏、工具、LVGL、GSP、无界面服务）都可以直接拷贝复用。

---

## 1. `app_store`：与 Vibe Mode 安全共存的 SPI-NAND LittleFS 挂载器

> 源码：`components/app_store/`

ESP-Mosaico 板载 128 MiB SPI-NAND 已经预置了 Vibe Mode 的 LittleFS 分区（内含 `/nand/ideas/` 等系统文件）。普通应用如果用默认参数挂载，极易误格式化或破坏几何信息。

### 核心安全设计（必抄模式）

1. **QIO 启动序列**：先拉高 `BSP_NAND_HOLD` / `BSP_NAND_WP`，用单线 SPI 读 Maker ID（支持 Winbond/Micron/GD 等）并锁存 Quad Enable（Feature `0xB0` bit 0），释放总线后再以 QIO 模式初始化 `spi_nand_flash_init_with_layers()`。
2. **只读 Superblock 容量探测（`volume_size()`）**：在正式挂载前，使用一组**禁止写/擦的 probe 回调**（`probe_prog`/`probe_erase` 直接返回 `LFS_ERR_IO`）读取既有 LittleFS Superblock 中的 `block_count * block_size`，把 `blockdev->geometry.disk_size` 精确收缩到卷原始大小，防止不同驱动计算的块数差异撑坏卷头。
3. **禁止格式化与扩张**：
   ```c
   const esp_vfs_littlefs_conf_t mc = {
       .base_path = "/nand",
       .blockdev = s.blockdev,
       .format_if_mount_failed = false,
       .read_only = false,
       .dont_mount = false,
       .grow_on_mount = false,
   };
   ```
4. **私有子目录隔离**：应用只读写 `/nand/<app_dir>/`（如 `APP_STORE_ROOT = "/nand/usb_host"`），绝不触碰 `/nand` 根目录其他文件。
5. **一次扫描 + 增量维护容量**：全卷 `esp_littlefs_blockdev_info()` 耗时可达数秒，因此放到后台任务开机测一次 `app_store_measure()`，之后每次写入/删除调用 `app_store_grew(delta_bytes)` 增量更新。

### 必配 `sdkconfig.defaults`

```ini
CONFIG_NAND_FLASH_ENABLE_BDL=y
CONFIG_LITTLEFS_OBJ_NAME_LEN=255
CONFIG_LITTLEFS_CACHE_SIZE=4096
CONFIG_LITTLEFS_LOOKAHEAD_SIZE=8192
CONFIG_LITTLEFS_MALLOC_STRATEGY_SPIRAM=y
```

---

## 2. `app_board`：Vibe Mode 系统偏好继承 + 震动/电量/物理按键

> 源码：`components/app_board/`

### 核心能力与 Vibe Mode 契约对齐

1. **严格按 `vibe-settings.md` 继承 Vibe Mode 系统偏好**（`read_vibe_defaults()`）：
   - 以 `NVS_READONLY` 打开 `sysmeta` 分区的 **`vibe_prefs`** 命名空间（**严禁擦除或格式化 `sysmeta`**）：
     - `lang` (`u32`)：`1` → 英文 (`APP_LANG_EN`)，`2` → 简中 (`APP_LANG_ZH`)
     - `haptics` (`u32`)：`0` 关，非 `0` 开
     - `brightness` (`u32`)：校验 `20..100` 后应用到 `bsp_display_brightness_set()`
   - 若 `vibe_prefs` 缺失条目，自动降级兼容 `mosaico_shared_get("system_language" / "haptics")`。
   - 用户在本应用内显式修改语言/亮度后，写入应用私有 NVS 命名空间（`"plug"`），**绝不回写修改 `sysmeta`**。
2. **定时震动反馈**：`app_board_haptic()`（10 ms 轻触，遵循震动总开关）与 `app_board_motor(strength_0_255, ms)`（游戏/手柄联动）。
3. **带节流的电池计量**：`app_board_battery(&soc, &charging, &current_ma)` 每 5 秒读一次 `bsp_battery_read()`，避免每帧 I2C 轮询拖慢渲染。
4. **双物理按键注册**：`app_board_init(ai_short_press_cb, boot_press_cb, ctx)` 同时接管 AI 键（短按返回；长按上电由 bootloader 处理进 Vibe Mode）与 Boot 键（`BSP_BUTTON_BOOT_GPIO` GPIO61，启动后可作普通功能键）。

---

## 3. `app_net`：非阻塞 Wi-Fi STA 状态机 + Vibe Mode 凭据继承 + mDNS/SNTP

> 源码：`components/app_net/`

### 核心设计亮点

1. **只读继承 Vibe Mode Wi-Fi 凭据**：
   - 启动优先级：应用自有 NVS（`"plug"`；若用户“忘记网络”则写入空串表示保持离线）→ Vibe Mode `sysmeta/shared`（`mosaico_shared_get("wifi_ssid")` / `mosaico_shared_get("wifi_password")`）。
   - **安全契约**：读取 `wifi_password` 时，**只有 `ESP_ERR_NVS_NOT_FOUND` 或空串才视为开放网络**；若返回 `ESP_ERR_NVS_INVALID_LENGTH` 或其他读错误，直接放弃该组凭据而不误连开放网络。
2. **全非阻塞扫描 / 入网 / 取消 / 忘记状态机**：
   - `app_net_scan()`、`app_net_join(ssid, pass)`、`app_net_cancel()`、`app_net_forget()` 永不阻塞 UI 渲染线程，由 `esp_timer` 工作回调串行化驱动，并以 `request_epoch` / `active_epoch` 防止快速连续操作间的旧事件污染新连接。
   - **20 秒入网超时自动回滚**：尝试新 Wi-Fi 失败或超时后，自动切回之前已保存的可用网络，避免用户输错密码后彻底断网。
   - 密码副本在每次使用/失败/取消后立即 `memset(0)` 清零；`esp_wifi_set_storage(WIFI_STORAGE_RAM)` 避免写坏底层 Wi-Fi NVS。
3. **功耗与联网服务**：
   - `esp_wifi_set_ps(WIFI_PS_NONE)` **仅在 `#if CONFIG_ESP_IRIS_TRANSPORT_TCP` 时启用**，普通构建保持省电。
   - 获取 IP 后自动启动 mDNS（在 TCP Iris 启用时广播 `_esp-iris._tcp`）和 SNTP 对时（主 `ntp.aliyun.com`，开启多服务器时自动备选 `pool.ntp.org`），提供 `app_net_clock("HH:MM")`。

---

## 4. `app_screen`：回调驱动 ESP-Iris 硬件 JPEG 截屏后端

> 源码：`components/app_screen/`

相比原始 RGB565 截屏（460 KiB），经 ESP32-S31 硬件 JPEG 压缩后仅约 30–60 KiB，在 UART/Wi-Fi ESP-Iris 链路上提速近 10 倍。组件已**完全解耦 UI/GSP**，通过回调即可接入任何渲染框架：

```c
#include "app_screen.h"

static esp_err_t my_capture_cb(uint16_t *dst_rgb565, uint32_t timeout_ms, void *ctx)
{
    /* 在渲染线程安全把当前 480x480 RGB565 帧拷贝进 dst_rgb565 */
    return copy_current_framebuffer(dst_rgb565, timeout_ms);
}

void init_screenshots(void)
{
    const app_screen_config_t cfg = {
        .width = 480,
        .height = 480,
        .default_quality = 92,
        .capture = my_capture_cb,
        .ctx = NULL,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(app_screen_start(&cfg));
}
```

- 编码自动降级保护：先尝试 YUV444（锐利）→ 若复杂画面超 320 KiB 缓冲则降级 YUV422 → 仍超限则降至质量 85，确保截屏永远不因画面纹理复杂而失败。
- 接入 `app_screen` 后无需再引入 `esp_mosaico_gsp_iris` 镜像组件。

---

## 5. `app_display`：CO5300 OLED + GSP 显示适配层

> 源码：`components/app_display/`

封装 ESP-Mosaico 480×480 CO5300 QSPI 显示屏与触摸初始化：
- `app_display_init(&display_cfg)` 填充 `esp_gsp_esp_lcd_config_t`，随后直接传给 `esp_gsp_esp_lcd_start(&ui_cfg, &display_cfg, &ui_handle)`。
- 推荐开启 `CONFIG_BSP_CO5300_ENABLE_TE=y` 消除撕裂。
