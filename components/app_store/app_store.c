// SPDX-License-Identifier: Apache-2.0
// Mounting follows the factory test: QIO bootstrap, then a writable LittleFS
// mount that keeps the geometry stored in the superblock (read by a probe
// whose callbacks cannot write).
#include "app_store.h"

#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bsp/esp_mosaico.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "spi_nand_flash.h"

#define ESP_LITTLEFS_RAW_API
#include "lfs.h"

static const char *TAG = "app_store";

#define NAND_CMD_GET_FEATURE 0x0F
#define NAND_CMD_SET_FEATURE 0x1F
#define NAND_CMD_READ_ID 0x9F
#define NAND_FEATURE_CONFIG 0xB0

static const char *const DIRS[PM__COUNT] = {"photos", "rec", "notes", "lapse"};
static const char PREFIX[PM__COUNT] = {'P', 'R', 'N', 'L'};
static const char *const EXT[PM__COUNT] = {".jpg", ".opus", ".txt", ""};

/* Reading a folder costs ~3 ms an item and stat() looks the name up from the
 * root (twice, with its date): half a second for a folder of recordings. So
 * each folder is read once, and app_store_changed() then stats only the item
 * it names. */
typedef struct {
    int idx;
    uint32_t size, mtime;
    char name[APP_FILE_NAME];
} item_t;

typedef struct {
    item_t *v; /* every item, newest first */
    int n, cap;
    int reserved_idx; /* Names handed to writers but not yet in the listing. */
    bool built;
} listing_t;

static struct {
    esp_blockdev_handle_t blockdev;
    spi_device_handle_t spi;
    bool bus_initialized, mounted;
    _Atomic bool measured;
    _Atomic uint32_t total_kb;
    uint32_t block;
    _Atomic int64_t used;       /* bytes */
    _Atomic int64_t used_delta; /* bytes changed while app_store_measure() runs */
    _Atomic int count[PM__COUNT];
    _Atomic uint16_t gen;
    SemaphoreHandle_t list_lock;
    listing_t lists[PM__COUNT];
} s;

static esp_err_t release_pin(gpio_num_t pin)
{
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << pin, .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_set_level(pin, 1), TAG, "preload");
    ESP_RETURN_ON_ERROR(gpio_config(&config), TAG, "config");
    return gpio_set_level(pin, 1);
}

static esp_err_t nand_xfer(spi_device_handle_t spi, uint8_t cmd, uint8_t addr, bool write, uint8_t *value)
{
    spi_transaction_ext_t t = {
        .base = {
            .flags = SPI_TRANS_VARIABLE_ADDR | SPI_TRANS_VARIABLE_CMD | SPI_TRANS_VARIABLE_DUMMY |
                     (write ? SPI_TRANS_USE_TXDATA : SPI_TRANS_USE_RXDATA),
            .length = write ? 8 : 0,
            .rxlength = write ? 0 : 8,
            .addr = addr,
            .cmd = cmd,
        },
        .address_bits = 8,
        .command_bits = 8,
    };
    if (write) {
        t.base.tx_data[0] = *value;
    }
    esp_err_t err = spi_device_transmit(spi, (spi_transaction_t *)&t);
    if (!write && err == ESP_OK) {
        *value = t.base.rx_data[0];
    }
    return err;
}

static esp_err_t enable_quad_mode(spi_device_handle_t spi)
{
    uint8_t maker = 0;
    ESP_RETURN_ON_ERROR(nand_xfer(spi, NAND_CMD_READ_ID, 0, false, &maker), TAG, "read id");
    switch (maker) {
    case 0xEF: /* Winbond */
    case 0x2C: /* Micron */
        return ESP_OK;
    case 0x52: case 0xC8: case 0xBA: case 0x0B: case 0xA1: case 0xC2:
        break;
    default:
        ESP_LOGE(TAG, "unsupported NAND maker 0x%02x", maker);
        return ESP_ERR_INVALID_RESPONSE;
    }
    uint8_t cfg = 0;
    ESP_RETURN_ON_ERROR(nand_xfer(spi, NAND_CMD_GET_FEATURE, NAND_FEATURE_CONFIG, false, &cfg), TAG, "get cfg");
    if (!(cfg & 1U)) {
        uint8_t set = cfg | 1U;
        ESP_RETURN_ON_ERROR(nand_xfer(spi, NAND_CMD_SET_FEATURE, NAND_FEATURE_CONFIG, true, &set), TAG, "set QE");
        ESP_RETURN_ON_ERROR(nand_xfer(spi, NAND_CMD_GET_FEATURE, NAND_FEATURE_CONFIG, false, &cfg), TAG, "verify QE");
        ESP_RETURN_ON_FALSE(cfg & 1U, ESP_ERR_INVALID_RESPONSE, TAG, "QE did not latch");
    }
    return ESP_OK;
}

static void close_all(void)
{
    if (s.blockdev) {
        s.blockdev->ops->release(s.blockdev);
        s.blockdev = NULL;
    }
    if (s.spi) {
        spi_bus_remove_device(s.spi);
        s.spi = NULL;
    }
    if (s.bus_initialized) {
        spi_bus_free(BSP_NAND_SPI_HOST);
        s.bus_initialized = false;
    }
}

static int probe_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *buf, lfs_size_t size)
{
    esp_blockdev_handle_t src = c->context;
    const uint64_t addr = (uint64_t)block * c->block_size + off;
    if (off > c->block_size || size > c->block_size - off || addr > src->geometry.disk_size ||
            size > src->geometry.disk_size - addr) {
        return LFS_ERR_IO;
    }
    return src->ops->read(src, buf, size, addr, size) == ESP_OK ? 0 : LFS_ERR_IO;
}

static int probe_prog(const struct lfs_config *c, lfs_block_t b, lfs_off_t o, const void *buf, lfs_size_t n)
{
    (void)c; (void)b; (void)o; (void)buf; (void)n;
    return LFS_ERR_IO;
}

static int probe_erase(const struct lfs_config *c, lfs_block_t b)
{
    (void)c; (void)b;
    return LFS_ERR_IO;
}

static int probe_sync(const struct lfs_config *c)
{
    (void)c;
    return 0;
}

/* Size of the volume as stored in its superblock. Never writes. */
static esp_err_t volume_size(esp_blockdev_handle_t src, uint64_t *bytes)
{
    const size_t page = src->geometry.read_size;
    if (page < 128 || page > UINT32_MAX || (page & (page - 1)) || src->geometry.write_size != page ||
            src->geometry.erase_size != page || !src->geometry.disk_size || src->geometry.disk_size % page) {
        return ESP_ERR_INVALID_ARG;
    }
    const struct lfs_config c = {
        .context = src, .read = probe_read, .prog = probe_prog, .erase = probe_erase, .sync = probe_sync,
        .read_size = page, .prog_size = page, .block_size = page, .block_count = 0,
        .cache_size = page, .lookahead_size = 16, .block_cycles = -1,
    };
    lfs_t fs;
    if (lfs_mount(&fs, &c)) {
        return ESP_FAIL;
    }
    struct lfs_fsinfo info;
    int r = lfs_fs_stat(&fs, &info);
    lfs_unmount(&fs);
    if (r) {
        return ESP_FAIL;
    }
    uint64_t stored = (uint64_t)info.block_count * info.block_size;
    if (!info.block_count || info.block_size != page || stored > src->geometry.disk_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    *bytes = stored;
    return ESP_OK;
}

static int name_index(app_media_t kind, const char *name)
{
    if (!name || strlen(name) >= APP_FILE_NAME || name[0] != PREFIX[kind] ||
            name[1] < '0' || name[1] > '9') {
        return -1;
    }
    char *end;
    long v = strtol(name + 1, &end, 10);
    if (end == name + 1 || v < 0 || v > 999999) {
        return -1;
    }
    if (kind == PM_REC) {
        if (strcasecmp(end, ".wav") && strcasecmp(end, ".opus") &&
                strcasecmp(end, ".ogg") && strcasecmp(end, ".mp3")) {
            return -1;
        }
    } else if (kind == PM_LAPSE ? *end != 0 : strcasecmp(end, EXT[kind]) != 0) {
        return -1;
    }
    return (int)v;
}

static int count_kind_fs(app_media_t kind)
{
    int count = 0;
    char dir[64];
    snprintf(dir, sizeof(dir), APP_STORE_ROOT "/%s", DIRS[kind]);
    DIR *d = opendir(dir);
    if (!d) {
        return 0;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (name_index(kind, e->d_name) >= 0) {
            count++;
        }
    }
    closedir(d);
    return count;
}

static void count_all(void)
{
    for (int k = 0; k < PM__COUNT; k++) {
        atomic_store(&s.count[k], count_kind_fs((app_media_t)k));
    }
}

esp_err_t app_store_mount(void)
{
    if (s.mounted) {
        return ESP_OK;
    }
    if (!s.list_lock) {
        s.list_lock = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s.list_lock, ESP_ERR_NO_MEM, TAG, "list lock");
    }
    int64_t t0 = esp_timer_get_time();
    ESP_RETURN_ON_ERROR(release_pin(BSP_NAND_HOLD), TAG, "HOLD");
    ESP_RETURN_ON_ERROR(release_pin(BSP_NAND_WP), TAG, "WP");
    const spi_device_interface_config_t dev = {
        .clock_speed_hz = BSP_NAND_FLASH_DEFAULT_CLOCK_HZ, .mode = 0, .spics_io_num = BSP_NAND_CS,
        .queue_size = BSP_NAND_FLASH_DEFAULT_QUEUE_SIZE, .flags = SPI_DEVICE_HALFDUPLEX,
    };
    const spi_bus_config_t boot_bus = {
        .mosi_io_num = BSP_NAND_D, .miso_io_num = BSP_NAND_Q, .sclk_io_num = BSP_NAND_CLK,
        .quadhd_io_num = GPIO_NUM_NC, .quadwp_io_num = GPIO_NUM_NC, .max_transfer_sz = 4096,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(BSP_NAND_SPI_HOST, &boot_bus, SPI_DMA_CH_AUTO), TAG, "boot bus");
    s.bus_initialized = true;
    esp_err_t err = spi_bus_add_device(BSP_NAND_SPI_HOST, &dev, &s.spi);
    if (err == ESP_OK) {
        err = enable_quad_mode(s.spi);
    }
    close_all();
    ESP_RETURN_ON_ERROR(err, TAG, "quad mode");

    const spi_bus_config_t bus = {
        .mosi_io_num = BSP_NAND_D, .miso_io_num = BSP_NAND_Q, .sclk_io_num = BSP_NAND_CLK,
        .quadhd_io_num = BSP_NAND_HOLD, .quadwp_io_num = BSP_NAND_WP, .max_transfer_sz = 4096,
    };
    err = spi_bus_initialize(BSP_NAND_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
    s.bus_initialized = err == ESP_OK;
    if (err == ESP_OK) {
        err = spi_bus_add_device(BSP_NAND_SPI_HOST, &dev, &s.spi);
    }
    if (err == ESP_OK) {
        spi_nand_flash_config_t nand = {
            .device_handle = s.spi, .gc_factor = 0, .io_mode = SPI_NAND_IO_MODE_QIO, .flags = SPI_DEVICE_HALFDUPLEX,
        };
        err = spi_nand_flash_init_with_layers(&nand, &s.blockdev);
    }
    uint64_t bytes = 0;
    if (err == ESP_OK) {
        err = volume_size(s.blockdev, &bytes);
    }
    if (err == ESP_OK) {
        s.blockdev->geometry.disk_size = bytes;
        const esp_vfs_littlefs_conf_t mc = {
            .base_path = "/nand", .blockdev = s.blockdev,
            .format_if_mount_failed = false, .read_only = false,
            .dont_mount = false, .grow_on_mount = false,
        };
        err = esp_vfs_littlefs_register(&mc);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE && err != ESP_ERR_NOT_SUPPORTED) {
            s.blockdev = NULL; /* LittleFS releases the device after taking ownership */
        }
    }
    if (err != ESP_OK) {
        close_all();
        ESP_LOGE(TAG, "NAND unavailable: %s", esp_err_to_name(err));
        return err;
    }
    s.mounted = true;
    atomic_store(&s.total_kb, (uint32_t)(bytes >> 10));
    s.block = (uint32_t)s.blockdev->geometry.read_size;
    mkdir(APP_STORE_ROOT, 0775);
    for (int k = 0; k < PM__COUNT; k++) {
        char dir[64];
        snprintf(dir, sizeof(dir), APP_STORE_ROOT "/%s", DIRS[k]);
        mkdir(dir, 0775);
    }
    count_all();
    ESP_LOGI(TAG, "/nand mounted (%lu KB) in %lld ms; photos %d, rec %d, notes %d, lapse %d",
             (unsigned long)atomic_load(&s.total_kb), (long long)((esp_timer_get_time() - t0) / 1000),
             atomic_load(&s.count[PM_PHOTO]), atomic_load(&s.count[PM_REC]), atomic_load(&s.count[PM_NOTE]),
             atomic_load(&s.count[PM_LAPSE]));
    return ESP_OK;
}

bool app_store_ok(void)
{
    return s.mounted;
}

void app_store_info(uint32_t *total_kb, uint32_t *free_kb)
{
    const bool measured = atomic_load_explicit(&s.measured, memory_order_acquire);
    const uint32_t total = atomic_load_explicit(&s.total_kb, memory_order_relaxed);
    const int64_t used_kb = atomic_load(&s.used) >> 10;
    *total_kb = measured ? total : 0;
    *free_kb = measured && used_kb < total ? (uint32_t)(total - (used_kb > 0 ? used_kb : 0)) : 0;
}

void app_store_measure(void)
{
    size_t total = 0, used = 0;
    const int64_t t0 = esp_timer_get_time();
    atomic_store(&s.used_delta, 0);
    if (s.mounted && esp_littlefs_blockdev_info(s.blockdev, &total, &used) == ESP_OK && total >= used) {
        const uint32_t total_kb = (uint32_t)(total >> 10);
        int64_t cur = (int64_t)used + atomic_exchange(&s.used_delta, 0);
        if (cur < 0) {
            cur = 0;
        }
        atomic_store_explicit(&s.total_kb, total_kb, memory_order_relaxed);
        atomic_store(&s.used, cur);
        atomic_store_explicit(&s.measured, true, memory_order_release);
        ESP_LOGI(TAG, "%lu of %lu KB in use, counted in %lld ms", (unsigned long)(cur >> 10),
                 (unsigned long)total_kb, (long long)((esp_timer_get_time() - t0) / 1000));
    }
}

void app_store_grew(int64_t bytes)
{
    if (!bytes || !s.block) {
        return;
    }
    const int64_t mag = bytes < 0 ? -bytes : bytes;
    const int64_t blocks = (mag + s.block - 1) / s.block * s.block;
    const int64_t delta = bytes < 0 ? -blocks : blocks;
    atomic_fetch_add(&s.used_delta, delta);
    atomic_fetch_add(&s.used, delta);
}

static int64_t file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (int64_t)st.st_size : 0;
}

const char *app_store_dir(app_media_t kind)
{
    return (unsigned)kind < PM__COUNT ? DIRS[kind] : "";
}

void app_store_path(app_media_t kind, const char *name, char *out, int cap)
{
    if (!out || cap <= 0) {
        return;
    }
    if ((unsigned)kind >= PM__COUNT || !name) {
        out[0] = '\0';
        return;
    }
    snprintf(out, (size_t)cap, APP_STORE_ROOT "/%s/%s", DIRS[kind], name);
}

static int cmp_desc(const void *a, const void *b)
{
    const item_t *ia = a, *ib = b;
    if (ia->idx != ib->idx) {
        return ib->idx - ia->idx;
    }
    return strcmp(ia->name, ib->name);
}

static bool stat_item(app_media_t kind, item_t *it)
{
    char path[APP_PATH_MAX];
    app_store_path(kind, it->name, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    it->size = (uint32_t)st.st_size;
    it->mtime = (uint32_t)st.st_mtime;
    return true;
}

/* The functions below run with list_lock held. */
static bool grow(listing_t *l, int want)
{
    if (want <= l->cap) {
        return true;
    }
    int cap = l->cap ? l->cap * 2 : 64;
    while (cap < want) {
        cap *= 2;
    }
    item_t *v = heap_caps_realloc(l->v, sizeof(item_t) * (size_t)cap, MALLOC_CAP_SPIRAM);
    if (!v) {
        return false;
    }
    l->v = v;
    l->cap = cap;
    return true;
}

static bool build(app_media_t kind)
{
    listing_t *l = &s.lists[kind];
    if (l->built) {
        return true;
    }
    char dir[64];
    snprintf(dir, sizeof(dir), APP_STORE_ROOT "/%s", DIRS[kind]);
    DIR *d = opendir(dir);
    if (!d) {
        return false;
    }
    bool ok = true;
    l->n = 0;
    struct dirent *e;
    while (ok && (e = readdir(d))) {
        const int idx = name_index(kind, e->d_name);
        if (idx >= 0 && (ok = grow(l, l->n + 1))) {
            item_t *it = &l->v[l->n++];
            *it = (item_t){.idx = idx};
            memcpy(it->name, e->d_name, strlen(e->d_name) + 1);
        }
    }
    closedir(d);
    if (!ok) {
        l->n = 0;
        return false;
    }
    qsort(l->v, (size_t)l->n, sizeof(item_t), cmp_desc);
    int kept = 0;
    for (int i = 0; i < l->n; i++) {
        if (stat_item(kind, &l->v[i])) {
            if (kept != i) {
                l->v[kept] = l->v[i];
            }
            kept++;
        }
    }
    l->n = kept;
    l->built = true;
    atomic_store(&s.count[kind], l->n);
    return true;
}

int app_store_list(app_media_t kind, app_file_t *out, int max, int offset)
{
    if (!s.mounted || (unsigned)kind >= PM__COUNT || !out || max <= 0) {
        return 0;
    }
    if (offset < 0) {
        offset = 0;
    }
    xSemaphoreTake(s.list_lock, portMAX_DELAY);
    build(kind);
    const listing_t *l = &s.lists[kind];
    int w = 0;
    for (int i = offset; i < l->n && w < max; i++) {
        app_file_t *f = &out[w++];
        memset(f, 0, sizeof(*f));
        memcpy(f->name, l->v[i].name, sizeof(f->name));
        f->size = l->v[i].size;
        f->mtime = l->v[i].mtime;
        f->type = kind == PM_PHOTO || kind == PM_LAPSE ? PFT_IMAGE : kind == PM_REC ? PFT_AUDIO : PFT_TEXT;
    }
    xSemaphoreGive(s.list_lock);
    return w;
}

int app_store_count(app_media_t kind)
{
    return (unsigned)kind < PM__COUNT ? atomic_load(&s.count[kind]) : 0;
}

uint16_t app_store_gen(void)
{
    return atomic_load(&s.gen);
}

void app_store_changed(app_media_t kind, const char *name)
{
    if (!s.mounted || (unsigned)kind >= PM__COUNT) {
        return;
    }
    const int idx = name ? name_index(kind, name) : -1;
    xSemaphoreTake(s.list_lock, portMAX_DELAY);
    listing_t *l = &s.lists[kind];
    if (l->built && idx < 0) {
        l->built = false;
        atomic_store(&s.count[kind], count_kind_fs(kind));
    } else if (l->built) {
        item_t it = {.idx = idx};
        memcpy(it.name, name, strlen(name) + 1);
        int i = 0;
        while (i < l->n && cmp_desc(&l->v[i], &it) < 0) {
            i++;
        }
        const bool listed = i < l->n && cmp_desc(&l->v[i], &it) == 0;
        if (!stat_item(kind, &it)) {
            if (listed) {
                memmove(&l->v[i], &l->v[i + 1], sizeof(item_t) * (size_t)(l->n - i - 1));
                l->n--;
            }
        } else if (listed) {
            l->v[i] = it;
        } else if (grow(l, l->n + 1)) {
            memmove(&l->v[i + 1], &l->v[i], sizeof(item_t) * (size_t)(l->n - i));
            l->v[i] = it;
            l->n++;
        } else {
            l->built = false; /* read again by the next listing */
        }
        atomic_store(&s.count[kind], l->built ? l->n : count_kind_fs(kind));
    } else {
        atomic_store(&s.count[kind], count_kind_fs(kind));
    }
    atomic_fetch_add(&s.gen, 1);
    xSemaphoreGive(s.list_lock);
}

bool app_store_new_name(app_media_t kind, char *out, int cap)
{
    if (!s.mounted || kind >= PM__COUNT || !out || cap <= 0) {
        return false;
    }
    xSemaphoreTake(s.list_lock, portMAX_DELAY);
    listing_t *l = &s.lists[kind];
    if (!build(kind)) {
        xSemaphoreGive(s.list_lock);
        return false; /* an unknown top could name an existing item */
    }
    int top = l->n ? l->v[0].idx : 0;
    if (top < l->reserved_idx) {
        top = l->reserved_idx;
    }
    bool ok = false;
    /* Reserve while locked: an item still being written is not listed yet. */
    static const char *const REC_EXTS[] = {".opus", ".wav", ".ogg", ".mp3"};
    for (int idx = top + 1; idx < top + 16 && idx <= 999999; idx++) {
        bool free_idx = true;
        if (kind == PM_REC) {
            for (size_t e = 0; e < sizeof(REC_EXTS) / sizeof(REC_EXTS[0]); e++) {
                item_t probe = {.idx = idx};
                snprintf(probe.name, sizeof(probe.name), "%c%04d%s", PREFIX[kind], idx, REC_EXTS[e]);
                if (stat_item(kind, &probe) || errno != ENOENT) {
                    free_idx = false;
                    break;
                }
            }
        } else {
            item_t probe = {.idx = idx};
            snprintf(probe.name, sizeof(probe.name), "%c%04d%s", PREFIX[kind], idx, EXT[kind]);
            free_idx = !stat_item(kind, &probe) && errno == ENOENT;
        }
        if (free_idx) {
            int n = snprintf(out, (size_t)cap, "%c%04d%s", PREFIX[kind], idx, EXT[kind]);
            if (n >= 0 && n < cap) {
                l->reserved_idx = idx;
                ok = true;
            }
            break;
        }
    }
    xSemaphoreGive(s.list_lock);
    return ok;
}

static bool remove_file(const char *path)
{
    const int64_t size = file_size(path);
    if (unlink(path) == 0) {
        app_store_grew(-size);
        return true;
    }
    return false;
}

static bool remove_tree_depth(const char *path, int depth)
{
    if (depth > 4) {
        return false;
    }
    DIR *d = opendir(path);
    if (!d) {
        return remove_file(path);
    }
    bool ok = true;
    struct dirent *e;
    char child[APP_PATH_MAX];
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        int n = snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        if (n <= 0 || n >= (int)sizeof(child)) {
            ok = false;
            continue;
        }
        struct stat st;
        if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            ok &= remove_tree_depth(child, depth + 1);
        } else {
            ok &= remove_file(child);
        }
    }
    closedir(d);
    if (rmdir(path) != 0) {
        ok = false;
    }
    return ok;
}

bool app_store_delete(app_media_t kind, const char *name)
{
    if (!s.mounted || (unsigned)kind >= PM__COUNT || name_index(kind, name) < 0) {
        return false;
    }
    char path[APP_PATH_MAX];
    app_store_path(kind, name, path, sizeof(path));
    bool ok;
    if (kind == PM_LAPSE) {
        ok = remove_tree_depth(path, 0);
    } else {
        ok = remove_file(path);
        if (!ok && errno != ENOENT) {
            return false;
        }
    }
    app_store_changed(kind, name);
    return ok;
}
