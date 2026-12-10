#!/usr/bin/env python3
"""Run actual drive probe and listing functions against bounded in-memory VFS spies."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "build-test/drive-probe"
FUNCTIONS = (
    "safe_rel_path", "drive_ready", "file_type", "cmp_entry", "f_drive_list",
    "drive_probe_busy_locked", "drive_probe_audio_idle", "drive_probe_publish", "drive_probe_stage",
    "drive_probe_ms", "drive_probe_pattern", "drive_probe_crc32", "drive_hash_path", "drive_probe_reply", "app_lib_drive_probe",
    "run_drive_probe", "f_drive_copy",
)


def function(source, name):
    match = re.search(r"^(?:static )?(?:[\w*]+\s+)+%s\([^;]*?\)\s*\{" % re.escape(name), source, re.M)
    if not match:
        raise RuntimeError("Missing production function " + name)
    depth, at = 1, match.end()
    while depth:
        depth += (source[at] == "{") - (source[at] == "}")
        at += 1
    return source[match.start():at] + "\n"


HARNESS = r'''
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "app_types.h"

typedef void *TaskHandle_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define USBH_DRIVE_PATH "/usb"
#define MALLOC_CAP_SPIRAM 1
#define DRIVE_SCAN_MAX 256
typedef struct { uint8_t state; uint16_t gen; } usbh_drive_info_t;
static unsigned critical, drive_depth, notifications, checks;
static bool mounted = true;
static uint16_t generation = 7;
static app_snapshot_t audio;
static int64_t clock_us;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define taskENTER_CRITICAL(m) do { (void)(m); CHECK(critical++ == 0); } while (0)
#define taskEXIT_CRITICAL(m) do { (void)(m); CHECK(critical-- == 1); } while (0)
static void *heap_caps_malloc(size_t bytes, int caps)
{ CHECK(!critical && caps == MALLOC_CAP_SPIRAM); return malloc(bytes); }
static void *heap_caps_calloc(size_t count, size_t bytes, int caps)
{ CHECK(!critical && caps == MALLOC_CAP_SPIRAM); return calloc(count, bytes); }
static void heap_caps_free(void *p) { CHECK(!critical); free(p); }
static void app_audio_snapshot(app_snapshot_t *out) { CHECK(!critical); *out = audio; }
static void usbh_drive_info(usbh_drive_info_t *out)
{ CHECK(!critical); *out = (usbh_drive_info_t){.state = mounted ? PDRV_READY : PDRV_NONE, .gen = generation}; }
static void usbh_drive_path(const char *rel, char *out, int cap)
{ snprintf(out, (size_t)cap, USBH_DRIVE_PATH "/%s", rel); }
static bool usbh_drive_begin(void) { CHECK(!critical); ++drive_depth; return mounted; }
static void usbh_drive_end(void) { CHECK(!critical && drive_depth > 0); --drive_depth; }
static void xTaskNotifyGive(TaskHandle_t task) { CHECK(!critical && task); ++notifications; }
static int count_items(void) { CHECK(!critical); return 48; }
static int64_t esp_timer_get_time(void) { return clock_us += 1000; }

static uint8_t file_data[244 * 1024 + 1];
static size_t file_size, position, partial_limit;
static char fixture_path[APP_PATH_MAX + sizeof(USBH_DRIVE_PATH)] = USBH_DRIVE_PATH "/.usb-host-io-probe.tmp";
static bool exists, fd_open, writable, synced;
static bool fail_write, fail_sync, fail_close, fail_unlink, corrupt_read, extra_byte, eof_early;
static unsigned opens, unlinks, syncs, closes;
static void io_check(void) { CHECK(!critical && drive_depth == 1); clock_us += 2000; }
static int probe_open(const char *path, int flags, ...)
{
    io_check(); ++opens;
    CHECK(!strcmp(path, fixture_path) && !fd_open);
    writable = (flags & O_ACCMODE) == O_WRONLY;
    if (writable) {
        CHECK((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL) && !(flags & O_TRUNC));
        if (exists) { errno = EEXIST; return -1; }
        exists = true; file_size = 0; synced = false;
    } else { CHECK(flags == O_RDONLY && exists && synced); }
    fd_open = true; position = 0;
    return 19;
}
static ssize_t probe_write(int fd, const void *data, size_t length)
{
    io_check(); CHECK(fd == 19 && fd_open && writable);
    if (fail_write) { errno = EIO; return -1; }
    if (partial_limit && length > partial_limit) length = partial_limit;
    CHECK(position + length < sizeof(file_data));
    memcpy(file_data + position, data, length); position += length;
    if (position > file_size) file_size = position;
    return (ssize_t)length;
}
static ssize_t probe_read(int fd, void *data, size_t length)
{
    io_check(); CHECK(fd == 19 && fd_open && !writable);
    if (eof_early) return 0;
    if (length > file_size - position) length = file_size - position;
    if (partial_limit && length > partial_limit) length = partial_limit;
    memcpy(data, file_data + position, length);
    if (corrupt_read && position == 0 && length) ((uint8_t *)data)[0] ^= 1;
    position += length;
    return (ssize_t)length;
}
static int probe_fsync(int fd)
{
    io_check(); CHECK(fd == 19 && fd_open && writable); ++syncs;
    if (fail_sync) { errno = EIO; return -1; }
    synced = true; return 0;
}
static int probe_fstat(int fd, struct stat *st)
{
    io_check(); CHECK(fd == 19 && fd_open && !writable);
    memset(st, 0, sizeof(*st)); st->st_mode = S_IFREG; st->st_size = (off_t)file_size;
    return 0;
}
static int probe_close(int fd)
{
    io_check(); CHECK(fd == 19 && fd_open); ++closes; fd_open = false;
    if (writable && extra_byte) file_data[file_size++] = 1;
    if (fail_close) { fail_close = false; errno = EIO; return -1; }
    return 0;
}
static int probe_unlink(const char *path)
{
    io_check(); CHECK(!fd_open && exists && !strcmp(path, USBH_DRIVE_PATH "/.usb-host-io-probe.tmp")); ++unlinks;
    if (fail_unlink) { errno = EACCES; return -1; }
    exists = false; return 0;
}

static bool directory_open, cached;
static unsigned directory_index, stat_calls;
static char directory_path[APP_PATH_MAX], cached_path[APP_PATH_MAX + APP_FILE_NAME];
static const char *const entries[] = {"zeta.wav", "Folder", "alpha.mp3", ".hidden"};
static DIR *probe_opendir(const char *path)
{
    CHECK(drive_depth == 1 && !directory_open);
    snprintf(directory_path, sizeof(directory_path), "%s", path);
    directory_open = true; directory_index = 0;
    return (DIR *)&directory_index;
}
static struct dirent *probe_readdir(DIR *dir)
{
    CHECK(directory_open && dir == (DIR *)&directory_index);
    static struct dirent entry;
    if (directory_index == sizeof(entries) / sizeof(entries[0])) return NULL;
    memset(&entry, 0, sizeof(entry));
    snprintf(entry.d_name, sizeof(entry.d_name), "%s", entries[directory_index]);
    entry.d_type = directory_index == 1 ? DT_DIR : DT_REG;
    snprintf(cached_path, sizeof(cached_path), "%s%s%s", directory_path,
             directory_path[strlen(directory_path) - 1] == '/' ? "" : "/", entry.d_name);
    ++directory_index; cached = true;
    return &entry;
}
static int probe_stat(const char *path, struct stat *st)
{
    /* Mirrors IDF's one-entry cache: a late stat after closedir cannot hit it. */
    CHECK(directory_open && cached && !strcmp(path, cached_path));
    memset(st, 0, sizeof(*st));
    st->st_size = directory_index * 100; st->st_mtime = directory_index * 10;
    cached = false; ++stat_calls; return 0;
}
static int probe_closedir(DIR *dir)
{ CHECK(directory_open && dir == (DIR *)&directory_index); directory_open = cached = false; return 0; }

#define open probe_open
#define read probe_read
#define write probe_write
#define close probe_close
#define fsync probe_fsync
#define fstat probe_fstat
#define unlink probe_unlink
#define opendir probe_opendir
#define readdir probe_readdir
#define closedir probe_closedir
#define stat(...) probe_stat(__VA_ARGS__)

@PRODUCTION@

static char reply[512];
static void command(const char *text)
{
    int n = app_lib_drive_probe(text, reply, sizeof(reply));
    CHECK(n > 0 && n < (int)sizeof(reply) && !critical);
}
static void reset(void)
{
    CHECK(!fd_open && !drive_depth && !critical);
    memset(&audio, 0, sizeof(audio));
    mounted = true; generation = 7; s.task = &s; s.copy = PCOPY_IDLE; s.copy_req = false;
    s_probe.pending = false;
    s_probe.result = (drive_probe_t){.stage = "idle"};
    exists = synced = false; file_size = position = partial_limit = 0;
    snprintf(fixture_path, sizeof(fixture_path), USBH_DRIVE_PATH "/.usb-host-io-probe.tmp");
    fail_write = fail_sync = fail_close = fail_unlink = corrupt_read = extra_byte = eof_early = false;
    opens = unlinks = syncs = closes = notifications = 0;
}
static void run(uint32_t bytes)
{
    command(bytes == 8192 ? "drive_probe 8192" : "drive_probe 32768");
    CHECK(strstr(reply, "\"state\":\"queued\"") && notifications == 1 && opens == 0);
    CHECK(!f_drive_copy(NULL));
    command("drive_probe 8192"); CHECK(strstr(reply, "busy") && notifications == 1);
    run_drive_probe();
    command("drive_probe");
    CHECK(!fd_open && !drive_depth && !s_probe.pending);
}
static void hash_fixture(const char *relative, const char *magic, size_t bytes, uint32_t expected)
{
    reset();
    snprintf(fixture_path, sizeof(fixture_path), USBH_DRIVE_PATH "/%s", relative);
    for (size_t i = 0; i < bytes; i++) file_data[i] = (uint8_t)((i * 17U) ^ (i >> 5) ^ 0x33U);
    memcpy(file_data, magic, 4); file_size = bytes; exists = synced = true;
    char text[APP_PATH_MAX + 12]; snprintf(text, sizeof(text), "drive_hash %s", relative);
    command(text); CHECK(strstr(reply, "\"kind\":\"hash\"") && opens == 0);
    CHECK(!f_drive_copy(NULL));
    run_drive_probe(); command("drive_probe");
    CHECK(s_probe.result.state == PROBE_DONE && s_probe.result.bytes == bytes && s_probe.result.verified == bytes);
    CHECK(s_probe.result.crc32 == expected && exists && file_size == bytes && opens == 1 && !unlinks && !syncs);
    CHECK(!s_probe.result.created && !s_probe.result.cleaned && !fd_open && !drive_depth);
    CHECK(strstr(reply, relative) && !memcmp(file_data, magic, 4));
}
int main(void)
{
    reset(); command("drive_probe"); CHECK(strstr(reply, "\"state\":\"idle\""));
    command("drive_probe 1"); CHECK(strstr(reply, "invalid_argument") && !notifications);
    mounted = false; command("drive_probe 8192"); CHECK(strstr(reply, "drive_unavailable"));
    mounted = true; audio.playing = true; command("drive_probe 8192"); CHECK(strstr(reply, "audio_busy"));
    audio.playing = false; audio.recording = true; command("drive_probe 8192"); CHECK(strstr(reply, "audio_busy"));
    audio.recording = false; audio.monitoring = true; command("drive_probe 8192"); CHECK(strstr(reply, "audio_busy"));
    audio.monitoring = false; audio.tuning = true; command("drive_probe 8192"); CHECK(strstr(reply, "audio_busy"));
    audio.tuning = false; s.copy = PCOPY_RUNNING; command("drive_probe 8192"); CHECK(strstr(reply, "busy") && !opens);

    reset(); partial_limit = 1777; run(8192);
    CHECK(s_probe.result.state == PROBE_DONE && s_probe.result.written == 8192 && s_probe.result.verified == 8192);
    CHECK(s_probe.result.created && s_probe.result.cleaned && !exists && syncs == 1 && opens == 2 && unlinks == 1);
    CHECK(strstr(reply, "\"cleaned\":true") && s_probe.result.total_ms > 0);
    reset(); run(32768); CHECK(s_probe.result.state == PROBE_DONE && s_probe.result.verified == 32768 && !exists);

    reset(); exists = true; file_size = 8; memcpy(file_data, "USERDATA", 8); run(8192);
    CHECK(s_probe.result.state == PROBE_FAILED && s_probe.result.error == EEXIST && !s_probe.result.created);
    CHECK(exists && file_size == 8 && !memcmp(file_data, "USERDATA", 8) && unlinks == 0 && syncs == 0);

    reset(); fail_write = true; run(8192); CHECK(s_probe.result.state == PROBE_FAILED && s_probe.result.cleaned && !exists);
    reset(); fail_sync = true; run(8192); CHECK(!strcmp(s_probe.result.stage, "sync") && s_probe.result.cleaned && opens == 1);
    reset(); fail_close = true; run(8192); CHECK(!strcmp(s_probe.result.stage, "close_write") && s_probe.result.cleaned && closes == 1);
    reset(); corrupt_read = true; run(8192); CHECK(!strcmp(s_probe.result.stage, "verify") && !s_probe.result.verified && !exists);
    reset(); eof_early = true; run(8192); CHECK(!strcmp(s_probe.result.stage, "read") && !exists);
    reset(); extra_byte = true; run(8192); CHECK(!strcmp(s_probe.result.stage, "verify_size") && !exists);
    reset(); fail_unlink = true; run(8192);
    CHECK(s_probe.result.state == PROBE_FAILED && exists && !s_probe.result.cleaned && s_probe.result.cleanup_error == EACCES);
    command("drive_probe 8192"); run_drive_probe(); CHECK(s_probe.result.error == EEXIST && unlinks == 1);

    reset(); command("drive_probe 8192"); ++generation; run_drive_probe();
    CHECK(!strcmp(s_probe.result.stage, "drive_changed") && opens == 0 && !drive_depth);
    reset(); command("drive_probe 8192"); mounted = false; run_drive_probe();
    CHECK(!strcmp(s_probe.result.stage, "drive_unavailable") && opens == 0 && !drive_depth);
    reset(); command("drive_probe 8192"); audio.playing = true; run_drive_probe();
    CHECK(!strcmp(s_probe.result.stage, "audio_busy") && opens == 0);

    CHECK((drive_probe_crc32(UINT32_MAX, (const uint8_t *)"123456789", 9) ^ UINT32_MAX) == 0xcbf43926);
    hash_fixture("USB_HOST/rec/R0024.mp3", "ID3\0", 8192, @MP3_CRC@);
    hash_fixture("USB_HOST/rec/R0026.opus", "OggS", 244 * 1024, @OPUS_CRC@);
    const char *invalid[] = {"drive_hash ", "drive_hash /a.opus", "drive_hash ../a.opus", "drive_hash USB_HOST/../a.opus",
        "drive_hash USB_HOST/./a.opus", "drive_hash USB_HOST/.. /a.opus", "drive_hash USB_HOST//a.opus", "drive_hash USB_HOST/", "drive_hash C:a.opus", "drive_hash a\\b.opus",
        "drive_hash a\"b.opus"};
    reset();
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) { command(invalid[i]); CHECK(strstr(reply, "invalid_path") && !notifications); }
    char too_long[APP_PATH_MAX + 12]; memset(too_long, 'a', sizeof(too_long));
    memcpy(too_long, "drive_hash ", 11); too_long[sizeof(too_long) - 1] = 0;
    command(too_long); CHECK(strstr(reply, "invalid_path") && !opens);
    reset(); exists = synced = true; file_size = DRIVE_HASH_MAX_BYTES + 1;
    command("drive_hash .usb-host-io-probe.tmp"); run_drive_probe();
    CHECK(s_probe.result.state == PROBE_FAILED && !strcmp(s_probe.result.stage, "size") && exists && !unlinks && !fd_open);
    reset(); exists = synced = true;
    command("drive_hash .usb-host-io-probe.tmp"); run_drive_probe();
    CHECK(s_probe.result.state == PROBE_DONE && s_probe.result.bytes == 0 && s_probe.result.crc32 == 0 && exists && !unlinks);

    reset(); app_file_t files[4]; stat_calls = 0;
    CHECK(f_drive_list(NULL, "", files, 4, 0) == 3 && stat_calls == 2 && !directory_open && !drive_depth);
    CHECK(!strcmp(files[0].name, "Folder") && files[0].type == PFT_DIR);
    CHECK(!strcmp(files[1].name, "alpha.mp3") && files[1].size == 300 && files[1].mtime == 30);
    CHECK(!strcmp(files[2].name, "zeta.wav") && files[2].size == 100 && files[2].mtime == 10);
    CHECK(f_drive_list(NULL, "USB_HOST/rec", files, 1, 1) == 1 && !strcmp(files[0].name, "alpha.mp3") && files[0].size == 300);
    CHECK(!drive_depth && !critical);
    printf("PASS actual drive probe ownership/integrity/cleanup, bounded MP3/Opus CRC32 and readdir-stat cache ordering (%u checks)\n", checks);
    return 0;
}
'''


def main():
    source = (ROOT / "components/app_lib/app_lib.c").read_text()
    state = source[source.index("static struct {"):source.index("/* ---- NAND library")]
    entry = re.search(r"typedef struct \{\s*char name\[APP_FILE_NAME\];[^}]+\} entry_t;", source)[0]
    bodies = "\n".join(function(source, name) for name in FUNCTIONS)
    if "run_drive_probe();" not in function(source, "lib_task"):
        raise RuntimeError("Existing library worker no longer dispatches the probe")
    OUT.mkdir(parents=True, exist_ok=True)
    native = OUT / "drive_probe.c"
    def fixture_crc(magic, length):
        data = bytearray(((i * 17) ^ (i >> 5) ^ 0x33) & 255 for i in range(length))
        data[:4] = magic
        return str(zlib.crc32(data)) + "U"
    harness = HARNESS.replace("@MP3_CRC@", fixture_crc(b"ID3\0", 8192)).replace(
        "@OPUS_CRC@", fixture_crc(b"OggS", 244 * 1024))
    native.write_text(harness.replace("@PRODUCTION@", state + "\n" + entry + "\n" + bodies))
    compiler = shlex.split(os.environ.get("CC") or (
        "/opt/homebrew/opt/llvm/bin/clang" if Path("/opt/homebrew/opt/llvm/bin/clang").exists()
        else shutil.which("clang") or "cc"))
    flags = ["-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             "-fno-omit-frame-pointer", "-fsanitize=address,undefined"]
    if sys.platform == "darwin":
        flags += ["-isysroot", subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()]
    binary = OUT / "drive-probe"
    subprocess.run([*compiler, *flags, "-I", str(ROOT / "components/app_types/include"),
                    str(native), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
