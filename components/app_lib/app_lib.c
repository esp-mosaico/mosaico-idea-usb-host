// SPDX-License-Identifier: Apache-2.0
#include "app_lib.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "app_audio.h"
#include "app_audio_codec.h"
#include "app_jpeg.h"
#include "app_pics.h"
#include "app_store.h"
#include "usbh_msc.h"

static const char *TAG = "app_lib";

#define WAV_HEADER 44
#define DRIVE_SCAN_MAX 256
#define COPY_CHUNK (16 * 1024)
#define COPY_DIR USBH_DRIVE_PATH "/USB_HOST"
#define DRAWING_QUALITY 90
#define TEXT_PEEK 4096

static struct {
    TaskHandle_t task;
    atomic_bool copy_req;
    atomic_uchar copy;
    atomic_ushort copy_done, copy_total;
} s;

#define DRIVE_PROBE_PATH USBH_DRIVE_PATH "/.usb-host-io-probe.tmp"
#define DRIVE_PROBE_CHUNK 4096U
#define DRIVE_PROBE_BUDGET_US (120LL * 1000 * 1000)
#define DRIVE_HASH_MAX_BYTES (2U * 1024 * 1024)
typedef enum { PROBE_IDLE, PROBE_QUEUED, PROBE_RUNNING, PROBE_DONE, PROBE_FAILED } probe_state_t;
typedef enum { PROBE_RW, PROBE_HASH } probe_kind_t;
typedef struct {
    probe_state_t state;
    probe_kind_t kind;
    const char *stage;
    char path[APP_PATH_MAX];
    uint32_t seq, bytes, written, verified, crc32;
    uint32_t create_ms, write_ms, sync_ms, read_ms, cleanup_ms, total_ms;
    uint16_t drive_gen;
    int error, cleanup_error;
    bool created, cleaned;
} drive_probe_t;
static struct {
    portMUX_TYPE mux;
    bool pending;
    drive_probe_t result;
} s_probe = {.mux = portMUX_INITIALIZER_UNLOCKED, .result = {.stage = "idle"}};

/* ---- NAND library -------------------------------------------------------------- */
static int lapse_frames(const char *name)
{
    char dir[APP_PATH_MAX];
    app_store_path(PM_LAPSE, name, dir, sizeof(dir));
    DIR *d = opendir(dir);
    if (!d) {
        return 0;
    }
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        n += e->d_name[0] == 'F';
    }
    closedir(d);
    return n;
}

static int f_media_list(void *ctx, app_media_t kind, app_file_t *out, int max, int offset)
{
    int n = app_store_list(kind, out, max, offset);
    for (int i = 0; i < n; i++) {
        if (kind == PM_REC) {
            char path[APP_PATH_MAX];
            app_store_path(kind, out[i].name, path, sizeof(path));
            FILE *f = fopen(path, "rb");
            app_audio_info_t info = {0};
            out[i].size = 0; /* Unknown or invalid audio has no estimated duration. */
            if (f) {
                if (app_audio_file_info(f, out[i].name, &info) == ESP_OK) {
                    out[i].size = info.duration_ms;
                }
                fclose(f); /* file_info borrows the FILE and restores its position. */
            }
        } else if (kind == PM_LAPSE) {
            out[i].size = (uint32_t)lapse_frames(out[i].name);
        }
    }
    return n;
}

static void lapse_frame_path(const char *name, int frame, char *out, int cap)
{
    char dir[APP_PATH_MAX];
    app_store_path(PM_LAPSE, name, dir, sizeof(dir));
    snprintf(out, (size_t)cap, "%.140s/F%04d.jpg", dir, frame + 1);
}

static bool f_media_picture(void *ctx, app_media_t kind, const char *name, int frame, pg_t *g, prect_t r)
{
    char path[APP_PATH_MAX];
    if (kind == PM_LAPSE) {
        lapse_frame_path(name, frame, path, sizeof(path));
    } else {
        app_store_path(kind, name, path, sizeof(path));
    }
    return app_pics_paint(path, g, r);
}

static bool f_media_delete(void *ctx, app_media_t kind, const char *name)
{
    char path[APP_PATH_MAX];
    app_store_path(kind, name, path, sizeof(path));
    app_pics_forget(path);
    return app_store_delete(kind, name);
}

static bool safe_basename(const char *name)
{
    return name && name[0] && name[0] != '.' && strlen(name) < APP_FILE_NAME &&
           !strchr(name, '/') && !strchr(name, '\\') && !strstr(name, "..");
}

static bool safe_rel_path(const char *rel)
{
    if (!rel) {
        return false;
    }
    if (!rel[0]) {
        return true;
    }
    if (rel[0] == '/' || strlen(rel) >= APP_PATH_MAX) {
        return false;
    }
    for (const char *p = rel; *p;) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 0 || (len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.')) {
            return false;
        }
        for (size_t i = 0; i < len; i++) {
            if (p[i] == '\\') {
                return false;
            }
        }
        p = slash ? slash + 1 : p + len;
    }
    return true;
}

static bool write_file(const char *path, const void *data, size_t len)
{
    struct stat st;
    const bool existed = stat(path, &st) == 0;
    const int64_t old = existed ? (int64_t)st.st_size : 0;
    char tmp[APP_PATH_MAX + 8];
    int tn = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (tn <= 0 || tn >= (int)sizeof(tmp)) {
        return false;
    }
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return false;
    }
    bool ok = len == 0 || fwrite(data, 1, len, f) == len;
    ok &= fflush(f) == 0;
    if (ok) {
        ok &= fsync(fileno(f)) == 0;
    }
    ok &= fclose(f) == 0;
    if (!ok) {
        unlink(tmp);
        return false;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    app_store_grew((int64_t)len - old);
    return true;
}

static bool f_note_save(void *ctx, const char *name, const char *text, char *saved, int cap)
{
    if (!text || !saved || cap <= 0) {
        return false;
    }
    char fresh[APP_FILE_NAME];
    if (!name || !name[0]) {
        if (!app_store_new_name(PM_NOTE, fresh, sizeof(fresh))) {
            return false;
        }
        name = fresh;
    } else if (!safe_basename(name)) {
        return false;
    }
    char path[APP_PATH_MAX];
    app_store_path(PM_NOTE, name, path, sizeof(path));
    if (!write_file(path, text, strlen(text))) {
        ESP_LOGW(TAG, "note %s not saved", name);
        return false;
    }
    snprintf(saved, (size_t)cap, "%s", name);
    app_store_changed(PM_NOTE, name);
    return true;
}

static int read_text(const char *path, char *buf, int cap)
{
    if (!path || !buf || cap <= 0) {
        return -1;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        return -1;
    }
    size_t got = cap > 1 ? fread(buf, 1, (size_t)(cap - 1), f) : 0;
    bool err = ferror(f) != 0;
    fclose(f);
    if (err) {
        buf[0] = 0;
        return -1;
    }
    buf[got] = 0;
    return (int)got;
}

static int f_note_load(void *ctx, const char *name, char *buf, int cap)
{
    if (!safe_basename(name)) {
        return -1;
    }
    char path[APP_PATH_MAX];
    app_store_path(PM_NOTE, name, path, sizeof(path));
    return read_text(path, buf, cap);
}

static bool f_drawing_save(void *ctx, const uint16_t *px, int w, int h, int stride)
{
    if (!px || w <= 0 || h <= 0 || stride < w) {
        return false;
    }
    size_t in_cap = 0, out_cap = 0, size = 0;
    uint16_t *in = app_jpeg_alloc((size_t)w * h * 2, false, &in_cap);
    uint8_t *out = app_jpeg_alloc(256 * 1024, true, &out_cap);
    bool ok = false;
    char name[APP_FILE_NAME];
    if (in && out) {
        for (int y = 0; y < h; y++) {
            memcpy(in + (size_t)y * w, px + (size_t)y * stride, (size_t)w * 2);
        }
        char path[APP_PATH_MAX];
        ok = app_jpeg_encode_rgb565(in, w, h, DRAWING_QUALITY, true, out, out_cap, &size) == ESP_OK && size &&
             app_store_new_name(PM_PHOTO, name, sizeof(name));
        if (ok) {
            app_store_path(PM_PHOTO, name, path, sizeof(path));
            ok = write_file(path, out, size);
        }
    }
    heap_caps_free(in);
    heap_caps_free(out);
    if (ok) {
        app_store_changed(PM_PHOTO, name);
    }
    return ok;
}

/* ---- drive ------------------------------------------------------------------------ */
static bool drive_ready(void)
{
    usbh_drive_info_t d;
    usbh_drive_info(&d);
    return d.state == PDRV_READY;
}

static uint8_t file_type(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) {
        return PFT_OTHER;
    }
    dot++;
    if (!strcasecmp(dot, "jpg") || !strcasecmp(dot, "jpeg")) {
        return PFT_IMAGE;
    }
    if (!strcasecmp(dot, "wav") || !strcasecmp(dot, "mp3") ||
            !strcasecmp(dot, "opus") || !strcasecmp(dot, "ogg")) {
        return PFT_AUDIO;
    }
    static const char *const text[] = {"txt", "md", "csv", "log", "json", "ini", "cfg", "c", "h", "py", "srt"};
    for (size_t i = 0; i < sizeof(text) / sizeof(text[0]); i++) {
        if (!strcasecmp(dot, text[i])) {
            return PFT_TEXT;
        }
    }
    return PFT_OTHER;
}

typedef struct {
    char name[APP_FILE_NAME];
    uint8_t type;
    uint32_t size, mtime;
} entry_t;

static int cmp_entry(const void *pa, const void *pb)
{
    const entry_t *a = pa, *b = pb;
    if ((a->type == PFT_DIR) != (b->type == PFT_DIR)) {
        return a->type == PFT_DIR ? -1 : 1;
    }
    return strcasecmp(a->name, b->name);
}

/* Folders first, then files by name; names longer than APP_FILE_NAME are
 * skipped rather than shown cut (they could not be opened). */
static int f_drive_list(void *ctx, const char *dir, app_file_t *out, int max, int offset)
{
    if (!safe_rel_path(dir) || !out || max <= 0) {
        return -1;
    }
    if (offset < 0) {
        offset = 0;
    }
    entry_t *list = heap_caps_malloc(sizeof(entry_t) * DRIVE_SCAN_MAX, MALLOC_CAP_SPIRAM);
    if (!list) {
        return -1;
    }
    char path[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH)];
    usbh_drive_path(dir, path, sizeof(path));
    DIR *d = usbh_drive_begin() ? opendir(path) : NULL;
    if (!d) {
        usbh_drive_end();
        heap_caps_free(list);
        return -1;
    }
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < DRIVE_SCAN_MAX) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= APP_FILE_NAME) {
            continue;
        }
        entry_t *entry = &list[n];
        memset(entry, 0, sizeof(*entry));
        snprintf(entry->name, sizeof(entry->name), "%s", e->d_name);
        entry->type = e->d_type == DT_DIR ? PFT_DIR : file_type(e->d_name);
        if (entry->type != PFT_DIR) {
            char full[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH) + APP_FILE_NAME];
            snprintf(full, sizeof(full), "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", entry->name);
            struct stat st;
            /* IDF FatFS caches this readdir's FILINFO until the next entry or
             * closedir. Consume it now instead of repeating path lookups. */
            if (stat(full, &st) == 0) {
                entry->size = (uint32_t)st.st_size;
                entry->mtime = (uint32_t)st.st_mtime;
            }
        }
        n++;
    }
    closedir(d);
    qsort(list, (size_t)n, sizeof(entry_t), cmp_entry);
    int w = 0;
    for (int i = offset; i < n && w < max; i++, w++) {
        app_file_t *f = &out[w];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), "%s", list[i].name);
        f->type = list[i].type;
        f->size = list[i].size;
        f->mtime = list[i].mtime;
    }
    usbh_drive_end();
    heap_caps_free(list);
    return w;
}

static bool f_drive_picture(void *ctx, const char *rel, pg_t *g, prect_t r)
{
    if (!safe_rel_path(rel) || !rel[0]) {
        return false;
    }
    char path[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH)];
    usbh_drive_path(rel, path, sizeof(path));
    return app_pics_paint(path, g, r);
}

/* Keeps valid UTF-8 and replaces anything else (GBK, Latin-1) byte by byte
 * with '?'; drops '\r'. */
static int clean_utf8(char *buf, int n)
{
    int w = 0;
    for (int i = 0; i < n;) {
        unsigned char c = (unsigned char)buf[i];
        int len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        bool ok = len > 0 && i + len <= n;
        for (int k = 1; ok && k < len; k++) {
            ok = ((unsigned char)buf[i + k] & 0xC0) == 0x80;
        }
        if (!ok) {
            if (i + len > n && len > 1) {
                break; /* a character cut at the end of the read */
            }
            buf[w++] = '?';
            i++;
            continue;
        }
        if (c != '\r') {
            memmove(buf + w, buf + i, (size_t)len);
            w += len;
        }
        i += len;
    }
    buf[w] = 0;
    return w;
}

static int f_drive_text(void *ctx, const char *rel, char *buf, int cap)
{
    if (!safe_rel_path(rel) || !rel[0] || !buf || cap <= 0) {
        return -1;
    }
    char path[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH)];
    usbh_drive_path(rel, path, sizeof(path));
    int n = usbh_drive_begin() ? read_text(path, buf, cap < TEXT_PEEK + 1 ? cap : TEXT_PEEK + 1) : -1;
    usbh_drive_end();
    return n < 0 ? -1 : clean_utf8(buf, n);
}

/* ---- bounded drive I/O diagnostic, owned by the existing library worker -------- */
static bool drive_probe_busy_locked(void)
{
    return s_probe.result.state == PROBE_QUEUED || s_probe.result.state == PROBE_RUNNING;
}

static bool drive_probe_audio_idle(void)
{
    /* The full snapshot is too large for a second copy on the worker's stack. */
    app_snapshot_t *audio = heap_caps_calloc(1, sizeof(*audio), MALLOC_CAP_SPIRAM);
    if (!audio) return false;
    app_audio_snapshot(audio);
    bool idle = !audio->recording && !audio->playing && !audio->monitoring && !audio->tuning;
    heap_caps_free(audio);
    return idle;
}

static void drive_probe_publish(const drive_probe_t *result)
{
    taskENTER_CRITICAL(&s_probe.mux);
    s_probe.result = *result;
    taskEXIT_CRITICAL(&s_probe.mux);
}

static void drive_probe_stage(drive_probe_t *result, const char *stage)
{
    result->stage = stage;
    drive_probe_publish(result);
}

static uint32_t drive_probe_ms(int64_t since)
{
    return (uint32_t)((esp_timer_get_time() - since) / 1000);
}

static uint8_t drive_probe_pattern(uint32_t offset)
{
    return (uint8_t)((offset * 73U) ^ (offset >> 8) ^ 0xA5U);
}

static uint32_t drive_probe_crc32(uint32_t crc, const uint8_t *data, size_t length)
{
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320U : 0);
    }
    return crc;
}

static bool drive_hash_path(const char *path)
{
    size_t length = strlen(path);
    if (!length || length >= APP_PATH_MAX || path[0] == '/' || path[length - 1] == '/' || strstr(path, "..")) return false;
    const char *segment = path;
    for (const char *p = path;; p++) {
        unsigned char c = (unsigned char)*p;
        if (!c || c == '/') {
            size_t n = (size_t)(p - segment);
            if (!n || (n == 1 && segment[0] == '.')) return false;
            if (!c) return true;
            segment = p + 1;
        } else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == ' ')) {
            /* Keep the relative path JSON-safe and exclude drive/escape syntax. */
            return false;
        }
    }
}

static int drive_probe_reply(const drive_probe_t *result, char *out, size_t cap)
{
    static const char *const states[] = {"idle", "queued", "running", "done", "failed"};
    if (result->kind == PROBE_HASH) {
        int n = snprintf(out, cap,
            "{\"ok\":%s,\"state\":\"%s\",\"kind\":\"hash\",\"path\":\"%s\",\"seq\":%lu,\"bytes\":%lu,"
            "\"verified\":%lu,\"crc32\":%lu,\"stage\":\"%s\",\"errno\":%d,\"ms\":{\"read_verify\":%lu,\"total\":%lu}}",
            result->state == PROBE_FAILED ? "false" : "true", states[result->state], result->path,
            (unsigned long)result->seq, (unsigned long)result->bytes, (unsigned long)result->verified,
            (unsigned long)result->crc32, result->stage, result->error,
            (unsigned long)result->read_ms, (unsigned long)result->total_ms);
        return n > 0 && (size_t)n < cap ? n : 0;
    }
    int n = snprintf(out, cap,
        "{\"ok\":%s,\"state\":\"%s\",\"kind\":\"rw\",\"path\":\"%s\",\"seq\":%lu,\"bytes\":%lu,\"written\":%lu,\"verified\":%lu,\"crc32\":%lu,"
        "\"stage\":\"%s\",\"errno\":%d,\"created\":%s,\"cleaned\":%s,\"cleanup_errno\":%d,"
        "\"ms\":{\"create\":%lu,\"write\":%lu,\"sync_close\":%lu,\"read_verify\":%lu,\"cleanup\":%lu,\"total\":%lu}}",
        result->state == PROBE_FAILED ? "false" : "true", states[result->state], result->path,
        (unsigned long)result->seq, (unsigned long)result->bytes, (unsigned long)result->written,
        (unsigned long)result->verified, (unsigned long)result->crc32, result->stage, result->error,
        result->created ? "true" : "false", result->cleaned ? "true" : "false", result->cleanup_error,
        (unsigned long)result->create_ms, (unsigned long)result->write_ms, (unsigned long)result->sync_ms,
        (unsigned long)result->read_ms, (unsigned long)result->cleanup_ms, (unsigned long)result->total_ms);
    return n > 0 && (size_t)n < cap ? n : 0;
}

int app_lib_drive_probe(const char *command, char *out, size_t cap)
{
    if (!command || !out || !cap) return 0;
    uint32_t bytes = 0;
    const char *relative = NULL;
    const char *error = NULL;
    if (!strcmp(command, "drive_probe 8192")) bytes = 8192;
    else if (!strcmp(command, "drive_probe 32768")) bytes = 32768;
    else if (!strncmp(command, "drive_hash ", 11)) {
        relative = command + 11;
        if (!drive_hash_path(relative)) error = "invalid_path";
    } else if (strcmp(command, "drive_probe")) error = "invalid_argument";
    usbh_drive_info_t drive = {0};
    if (!error && (bytes || relative)) {
        usbh_drive_info(&drive);
        if (!s.task || drive.state != PDRV_READY) error = "drive_unavailable";
        else if (!drive_probe_audio_idle()) error = "audio_busy";
    }
    drive_probe_t result;
    bool notify = false;
    taskENTER_CRITICAL(&s_probe.mux);
    if (!error && (bytes || relative)) {
        if (drive_probe_busy_locked() || s.copy == PCOPY_RUNNING) error = "busy";
        else {
            uint32_t seq = s_probe.result.seq + 1;
            s_probe.result = (drive_probe_t){.state = PROBE_QUEUED, .stage = "queued", .seq = seq ? seq : 1,
                                           .kind = relative ? PROBE_HASH : PROBE_RW,
                                           .bytes = bytes, .drive_gen = drive.gen};
            snprintf(s_probe.result.path, sizeof(s_probe.result.path), "%s", relative ? relative : ".usb-host-io-probe.tmp");
            s_probe.pending = true;
            notify = true;
        }
    }
    result = s_probe.result;
    taskEXIT_CRITICAL(&s_probe.mux);
    if (notify) xTaskNotifyGive(s.task);
    if (error) {
        int n = snprintf(out, cap, "{\"ok\":false,\"error\":\"%s\"}", error);
        return n > 0 && (size_t)n < cap ? n : 0;
    }
    return drive_probe_reply(&result, out, cap);
}

static void run_drive_probe(void)
{
    taskENTER_CRITICAL(&s_probe.mux);
    if (!s_probe.pending) {
        taskEXIT_CRITICAL(&s_probe.mux);
        return;
    }
    drive_probe_t result = s_probe.result;
    s_probe.pending = false;
    result.state = PROBE_RUNNING;
    s_probe.result = result;
    taskEXIT_CRITICAL(&s_probe.mux);

    const int64_t started = esp_timer_get_time();
    int fd = -1;
    uint8_t *buffer = NULL;
    uint32_t crc = UINT32_MAX;
    char path[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH)];
    const char *failed_stage = NULL;
    uint32_t *timing = NULL;
    int64_t phase = started;
    bool drive_locked = false;
    usbh_drive_info_t drive;
    if (!drive_probe_audio_idle()) { result.error = EBUSY; failed_stage = "audio_busy"; goto done; }
    drive_locked = true;
    if (!usbh_drive_begin()) { result.error = ENODEV; failed_stage = "drive_unavailable"; goto done; }
    usbh_drive_info(&drive);
    if (drive.gen != result.drive_gen) { result.error = ENODEV; failed_stage = "drive_changed"; goto done; }
    buffer = heap_caps_malloc(DRIVE_PROBE_CHUNK, MALLOC_CAP_SPIRAM);
    if (!buffer) { result.error = ENOMEM; failed_stage = "allocate"; goto done; }
    usbh_drive_path(result.path, path, sizeof(path));

    if (result.kind == PROBE_RW) {
        drive_probe_stage(&result, "create");
        timing = &result.create_ms;
        phase = esp_timer_get_time();
        fd = open(DRIVE_PROBE_PATH, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) goto io_failed;
        result.created = true;
        *timing = drive_probe_ms(phase);

        drive_probe_stage(&result, "write");
        timing = &result.write_ms;
        phase = esp_timer_get_time();
        while (result.written < result.bytes) {
            if (esp_timer_get_time() - started >= DRIVE_PROBE_BUDGET_US) { errno = ETIMEDOUT; goto io_failed; }
            uint32_t count = result.bytes - result.written;
            if (count > DRIVE_PROBE_CHUNK) count = DRIVE_PROBE_CHUNK;
            for (uint32_t i = 0; i < count; i++) buffer[i] = drive_probe_pattern(result.written + i);
            ssize_t n = write(fd, buffer, count);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { if (n == 0) errno = EIO; goto io_failed; }
            result.written += (uint32_t)n;
        }
        *timing = drive_probe_ms(phase);

        drive_probe_stage(&result, "sync");
        timing = &result.sync_ms;
        phase = esp_timer_get_time();
        if (fsync(fd) != 0) goto io_failed;
        int closing = fd;
        fd = -1; /* close can consume the descriptor even when it reports an error. */
        if (close(closing) != 0) { result.stage = "close_write"; goto io_failed; }
        *timing = drive_probe_ms(phase);
    }

    drive_probe_stage(&result, "read");
    timing = &result.read_ms;
    phase = esp_timer_get_time();
    fd = open(path, O_RDONLY);
    if (fd < 0) { result.stage = "open_read"; goto io_failed; }
    if (result.kind == PROBE_HASH) {
        struct stat st;
        if (fstat(fd, &st) != 0) { result.stage = "stat"; goto io_failed; }
        if (!S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > DRIVE_HASH_MAX_BYTES) {
            result.stage = "size";
            errno = EFBIG;
            goto io_failed;
        }
        result.bytes = (uint32_t)st.st_size;
        drive_probe_stage(&result, "read");
    }
    while (result.verified < result.bytes) {
        if (esp_timer_get_time() - started >= DRIVE_PROBE_BUDGET_US) { errno = ETIMEDOUT; goto io_failed; }
        uint32_t count = result.bytes - result.verified;
        if (count > DRIVE_PROBE_CHUNK) count = DRIVE_PROBE_CHUNK;
        ssize_t n = read(fd, buffer, count);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (n == 0) errno = EIO; goto io_failed; }
        for (ssize_t i = 0; i < n; i++) {
            if (result.kind == PROBE_RW && buffer[i] != drive_probe_pattern(result.verified)) {
                result.stage = "verify";
                errno = EIO;
                goto io_failed;
            }
            result.verified++;
        }
        crc = drive_probe_crc32(crc, buffer, (size_t)n);
    }
    if (read(fd, buffer, 1) != 0) { result.stage = "verify_size"; errno = EIO; goto io_failed; }
    int closing = fd;
    fd = -1;
    if (close(closing) != 0) { result.stage = "close_read"; goto io_failed; }
    *timing = drive_probe_ms(phase);
    result.crc32 = ~crc;
    goto done;

io_failed:
    result.error = errno ? errno : EIO;
    failed_stage = result.stage;
    if (timing) *timing = drive_probe_ms(phase);
done:
    if (fd >= 0) {
        int err = close(fd);
        if (err != 0 && !result.error) { result.error = errno ? errno : EIO; failed_stage = "close"; }
    }
    if (result.created) {
        drive_probe_stage(&result, "cleanup");
        phase = esp_timer_get_time();
        result.cleaned = unlink(DRIVE_PROBE_PATH) == 0;
        result.cleanup_error = result.cleaned ? 0 : (errno ? errno : EIO);
        result.cleanup_ms = drive_probe_ms(phase);
        if (!result.cleaned && !result.error) { result.error = result.cleanup_error; failed_stage = "cleanup"; }
    }
    if (drive_locked) usbh_drive_end();
    heap_caps_free(buffer);
    result.total_ms = drive_probe_ms(started);
    result.state = result.error ? PROBE_FAILED : PROBE_DONE;
    result.stage = failed_stage ? failed_stage : "done";
    drive_probe_publish(&result);
}

/* ---- copy to the drive ------------------------------------------------------------ */
static bool wav_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && !strcasecmp(dot, ".wav");
}

static uint32_t wav_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The old recorder's canonical PCM16, mono, 16 kHz header. Other WAV layouts
 * and damaged files are never rewritten or removed by these compatibility paths. */
static bool legacy_wav_header(const uint8_t *head, size_t n)
{
    return n >= WAV_HEADER && !memcmp(head, "RIFF", 4) && !memcmp(head + 8, "WAVEfmt ", 8) &&
           wav_u32(head + 16) == 16 && head[20] == 1 && head[21] == 0 &&
           head[22] == 1 && head[23] == 0 && wav_u32(head + 24) == 16000 &&
           wav_u32(head + 28) == 32000 && head[32] == 2 && head[33] == 0 &&
           head[34] == 16 && head[35] == 0 && !memcmp(head + 36, "data", 4);
}

/* Only old streaming WAVs have placeholder sizes. Opus/MP3 and ordinary WAVs
 * are copied byte for byte. */
static void wav_sizes(uint8_t *head, size_t n, uint32_t file_size)
{
    if (file_size < WAV_HEADER || !legacy_wav_header(head, n) ||
            wav_u32(head + 4) != UINT32_MAX || wav_u32(head + 40) != UINT32_MAX) {
        return;
    }
    const uint32_t riff = file_size - 8, data = file_size - WAV_HEADER;
    for (unsigned i = 0; i < 4; i++) {
        head[4 + i] = (uint8_t)(riff >> (8 * i));
        head[40 + i] = (uint8_t)(data >> (8 * i));
    }
}

/* NAND to drive; hold a single drive bracket per file so an unplug can never
 * unregister the VFS while out is open. */
static bool copy_file(const char *from, const char *to, uint8_t *buf, bool wav, bool always_overwrite)
{
    struct stat a, b;
    if (stat(from, &a) != 0) {
        return false;
    }
    FILE *in = fopen(from, "rb");
    if (!in) {
        return false;
    }
    bool ok = usbh_drive_begin();
    if (!ok) {
        usbh_drive_end();
        fclose(in);
        return false;
    }
    if (!always_overwrite && stat(to, &b) == 0 && b.st_size == a.st_size) { /* copied before */
        usbh_drive_end();
        fclose(in);
        return true;
    }
    FILE *out = fopen(to, "wb");
    ok = out != NULL;
    for (bool first = true; ok; first = false) {
        size_t n = fread(buf, 1, COPY_CHUNK, in);
        if (n == 0) {
            ok = !ferror(in);
            break;
        }
        if (first && wav) {
            wav_sizes(buf, n, (uint32_t)a.st_size);
        }
        ok = fwrite(buf, 1, n, out) == n;
    }
    if (out) {
        ok &= fclose(out) == 0;
        if (!ok) {
            unlink(to);
        }
    }
    usbh_drive_end();
    ok &= fclose(in) == 0;
    return ok;
}

static void drive_mkdir(const char *path)
{
    if (usbh_drive_begin()) {
        mkdir(path, 0775);
    }
    usbh_drive_end();
}

static int count_items(void)
{
    int n = 0;
    for (int k = 0; k < PM__COUNT; k++) {
        n += app_store_count((app_media_t)k);
    }
    return n;
}

static bool copy_kind(app_media_t kind, app_file_t *files, uint8_t *buf)
{
    char dst_dir[APP_PATH_MAX];
    snprintf(dst_dir, sizeof(dst_dir), COPY_DIR "/%s", app_store_dir(kind));
    drive_mkdir(dst_dir);
    int n = app_store_list(kind, files, APP_FILES, 0);
    for (int offset = 0; n > 0; offset += n, n = app_store_list(kind, files, APP_FILES, offset)) {
        for (int i = 0; i < n; i++) {
            char from[APP_PATH_MAX], to[APP_PATH_MAX + APP_FILE_NAME + 2];
            app_store_path(kind, files[i].name, from, sizeof(from));
            snprintf(to, sizeof(to), "%s/%s", dst_dir, files[i].name);
            bool ok;
            if (kind == PM_LAPSE) {
                drive_mkdir(to);
                DIR *ld = opendir(from);
                ok = ld != NULL;
                struct dirent *le;
                while (ok && (le = readdir(ld))) {
                    if (le->d_name[0] != 'F' || strlen(le->d_name) >= APP_FILE_NAME) {
                        continue;
                    }
                    char ff[APP_PATH_MAX + APP_FILE_NAME], tf[APP_PATH_MAX + APP_FILE_NAME * 2 + 4];
                    int flen = snprintf(ff, sizeof(ff), "%s/%s", from, le->d_name);
                    int tlen = snprintf(tf, sizeof(tf), "%s/%s", to, le->d_name);
                    ok = flen > 0 && flen < (int)sizeof(ff) && tlen > 0 && tlen < (int)sizeof(tf) &&
                         copy_file(ff, tf, buf, false, false);
                }
                if (ld) {
                    closedir(ld);
                }
            } else {
                ok = copy_file(from, to, buf, kind == PM_REC && wav_name(files[i].name), kind == PM_NOTE);
            }
            if (!ok || !drive_ready()) {
                ESP_LOGW(TAG, "copy stopped at %s", from);
                return false;
            }
            s.copy_done++;
        }
        if (n < APP_FILES) {
            break;
        }
    }
    return true;
}

static void run_copy(void)
{
    uint8_t *buf = heap_caps_malloc(COPY_CHUNK, MALLOC_CAP_SPIRAM);
    app_file_t *files = heap_caps_malloc(sizeof(app_file_t) * APP_FILES, MALLOC_CAP_SPIRAM);
    s.copy_done = 0;
    s.copy_total = (uint16_t)count_items();
    bool ok = buf && files && drive_ready();
    if (ok) {
        drive_mkdir(COPY_DIR);
        for (int k = 0; ok && k < PM__COUNT; k++) {
            ok = copy_kind((app_media_t)k, files, buf);
        }
    }
    heap_caps_free(buf);
    heap_caps_free(files);
    s.copy = ok ? PCOPY_DONE : PCOPY_FAILED;
    ESP_LOGI(TAG, "copy %s: %u of %u", ok ? "done" : "failed", s.copy_done, s.copy_total);
}

static bool f_drive_copy(void *ctx)
{
    if (!s.task || !drive_ready()) {
        return false;
    }
    uint16_t total = (uint16_t)count_items();
    taskENTER_CRITICAL(&s_probe.mux);
    if (s.copy == PCOPY_RUNNING || drive_probe_busy_locked()) {
        taskEXIT_CRITICAL(&s_probe.mux);
        return false;
    }
    s.copy = PCOPY_RUNNING;
    s.copy_done = 0;
    s.copy_total = total;
    atomic_store(&s.copy_req, true);
    taskEXIT_CRITICAL(&s_probe.mux);
    xTaskNotifyGive(s.task);
    return true;
}

/* Only a complete, recognized legacy WAV header with no payload is empty.
 * A short compressed recording, a partial header, or unknown data is user data. */
static bool empty_legacy_wav(const app_file_t *file)
{
    if (file->size != WAV_HEADER || !wav_name(file->name)) {
        return false;
    }
    char path[APP_PATH_MAX];
    app_store_path(PM_REC, file->name, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    uint8_t head[WAV_HEADER];
    bool ok = fread(head, 1, sizeof(head), f) == sizeof(head) && fgetc(f) == EOF && !ferror(f);
    ok &= fclose(f) == 0;
    if (!ok || !legacy_wav_header(head, sizeof(head))) {
        return false;
    }
    const uint32_t riff = wav_u32(head + 4), data = wav_u32(head + 40);
    return (riff == 36 && data == 0) || (riff == UINT32_MAX && data == UINT32_MAX);
}

static void drop_empty_recordings(void)
{
    app_file_t *files = heap_caps_malloc(sizeof(app_file_t) * APP_FILES, MALLOC_CAP_SPIRAM);
    if (!files) {
        return;
    }
    int count = app_store_count(PM_REC);
    for (int offset = count > 0 ? (count - 1) / APP_FILES * APP_FILES : -1; offset >= 0; offset -= APP_FILES) {
        int n = app_store_list(PM_REC, files, APP_FILES, offset);
        for (int i = 0; i < n; i++) {
            if (empty_legacy_wav(&files[i])) {
                ESP_LOGW(TAG, "removing empty legacy WAV %s", files[i].name);
                app_store_delete(PM_REC, files[i].name);
            }
        }
    }
    heap_caps_free(files);
}

/* After a mount LittleFS reads every block in use before it hands out the
 * first one (as long as app_store_measure): spend that here rather than at the
 * start of a recording or a photo. A file past the inline size takes a block. */
static void warm_allocator(void)
{
    char path[] = APP_STORE_ROOT "/.warm";
    uint8_t zero[512] = {0};
    const int64_t t0 = esp_timer_get_time();
    FILE *f = fopen(path, "wb");
    if (!f) {
        return;
    }
    if (fwrite(zero, 1, sizeof(zero), f) != sizeof(zero) || fclose(f) != 0) {
        ESP_LOGW(TAG, "allocator warmup write failed");
    }
    unlink(path);
    ESP_LOGI(TAG, "allocator ready in %lld ms", (long long)((esp_timer_get_time() - t0) / 1000));
}

/* The first listing of a folder stats every item: done here before a page waits on it. */
static void warm_lists(void)
{
    const int64_t t0 = esp_timer_get_time();
    app_file_t one;
    for (int k = 0; k < PM__COUNT; k++) {
        app_store_list((app_media_t)k, &one, 1, 0);
    }
    ESP_LOGI(TAG, "lists ready in %lld ms", (long long)((esp_timer_get_time() - t0) / 1000));
}

static void lib_task(void *arg)
{
    warm_lists();
    drop_empty_recordings();
    app_store_measure();
    warm_allocator();
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (atomic_exchange(&s.copy_req, false)) {
            run_copy();
        }
        run_drive_probe();
    }
}

esp_err_t app_lib_start(void)
{
    /* PSRAM stack: this task must never write flash (NVS) or DMA from its stack.
     * File calls on LittleFS and FAT can each go several KB deep. */
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCoreWithCaps(lib_task, "app_lib", 8192, NULL, 3, &s.task, 1,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "task");
    return ESP_OK;
}

void app_lib_bind(app_platform_t *pf)
{
    pf->media_list = f_media_list;
    pf->media_picture = f_media_picture;
    pf->media_delete = f_media_delete;
    pf->note_save = f_note_save;
    pf->note_load = f_note_load;
    pf->drawing_save = f_drawing_save;
    pf->drive_list = f_drive_list;
    pf->drive_picture = f_drive_picture;
    pf->drive_text = f_drive_text;
    pf->drive_copy = f_drive_copy;
}

void app_lib_snapshot(app_snapshot_t *out)
{
    out->nand_ok = app_store_ok();
    app_store_info(&out->nand_total_kb, &out->nand_free_kb);
    for (int k = 0; k < PM__COUNT; k++) {
        out->n_media[k] = (uint16_t)app_store_count((app_media_t)k);
    }
    out->media_gen = app_store_gen();
    usbh_drive_info_t d;
    usbh_drive_info(&d);
    out->drive = d.state;
    snprintf(out->drive_label, sizeof(out->drive_label), "%s", d.name);
    out->drive_total_mb = d.total_mb;
    out->drive_free_mb = d.free_mb;
    out->drive_gen = d.gen;
    out->copy = s.copy;
    out->copy_done = s.copy_done;
    out->copy_total = s.copy_total;
}
