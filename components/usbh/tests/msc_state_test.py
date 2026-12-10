#!/usr/bin/env python3
"""Drive state after a failed MSC install and unplug, with the actual usbh_msc.c functions."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / "build-test/msc-state"
SOURCE = ROOT / "components/usbh/usbh_msc.c"
FUNCTIONS = ("mount", "unmount", "usbh_msc_gone")


def function(source, name):
    found = re.search(r"^(?:static )?(?:[\w*]+\s+)+%s\([^;]*?\)\s*\{" % re.escape(name), source, re.M)
    if not found:
        raise RuntimeError("Missing production function " + name)
    depth, at = 1, found.end()
    while depth:
        depth += (source[at] == "{") - (source[at] == "}")
        at += 1
    return source[found.start():at] + "\n"


HARNESS = r'''
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "usbh_msc.h"

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
static const char *TAG = "usbh_msc";
static const char *esp_err_to_name(esp_err_t err) { return err == ESP_OK ? "ESP_OK" : "ESP_FAIL"; }
static void log_line(const char *tag, const char *format, ...) { (void)tag; (void)format; }
#define ESP_LOGI(tag, ...) log_line(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) log_line(tag, __VA_ARGS__)

static const char *scenario = "setup";
#define CHECK(cond)                                              \
    do {                                                         \
        if (!(cond)) {                                           \
            printf("FAIL %s: %s (line %d)\n", scenario, #cond, __LINE__); \
            exit(1);                                             \
        }                                                        \
    } while (0)

typedef void *QueueHandle_t;
typedef int *SemaphoreHandle_t;
#define portMAX_DELAY 0xffffffffu
static int lock_held, io_held;
static int xSemaphoreTake(SemaphoreHandle_t lock, uint32_t wait) { (void)wait; CHECK(!*lock); *lock = 1; return 1; }
static int xSemaphoreGive(SemaphoreHandle_t lock) { CHECK(*lock); *lock = 0; return 1; }
static int xSemaphoreTakeRecursive(SemaphoreHandle_t lock, uint32_t wait) { (void)wait; ++*lock; return 1; }
static int xSemaphoreGiveRecursive(SemaphoreHandle_t lock) { CHECK(*lock > 0); --*lock; return 1; }
static int64_t esp_timer_get_time(void) { static int64_t now; return now += 1000; }
static size_t test_strlcpy(char *out, const char *in, size_t cap)
{
    size_t n = strlen(in);
    if (cap) {
        size_t k = n < cap - 1 ? n : cap - 1;
        memcpy(out, in, k);
        out[k] = 0;
    }
    return n;
}
#define strlcpy test_strlcpy

typedef struct msc_device *msc_host_device_handle_t;
typedef struct msc_volume *msc_host_vfs_handle_t;
#define MSC_STR_DESC_SIZE 32
typedef struct { wchar_t iProduct[MSC_STR_DESC_SIZE]; } msc_host_device_info_t;
typedef struct { bool format_if_mount_failed; int max_files; size_t allocation_unit_size; } esp_vfs_fat_mount_config_t;

@STATE@

void usbh_msc_gone(uint8_t addr);

/* usbh_mon runs on_gone() for this address while the MSC task waits in the install or the register */
static uint8_t leaves_during_install, leaves_during_register;
static uint8_t state_after_leaving;
static esp_err_t install_result, register_result;
static struct msc_device { int unused; } drives[4];
static struct msc_volume { int unused; } volume;
static int installs, uninstalls, unregisters;
static int last_status;

static void leave(uint8_t addr)
{
    usbh_msc_gone(addr);
    state_after_leaving = s.info.state;
}

static esp_err_t msc_host_install_device(uint8_t addr, msc_host_device_handle_t *out)
{
    CHECK(addr && !lock_held);
    if (leaves_during_install) {
        leave(leaves_during_install);
    }
    if (install_result != ESP_OK) {
        return install_result;
    }
    *out = &drives[installs++ % 4];
    return ESP_OK;
}

static esp_err_t msc_host_uninstall_device(msc_host_device_handle_t dev) { CHECK(dev); uninstalls++; return ESP_OK; }

static esp_err_t msc_host_get_device_info(msc_host_device_handle_t dev, msc_host_device_info_t *info)
{
    CHECK(dev);
    memset(info, 0, sizeof(*info));
    const char *name = "Drive";
    for (int i = 0; name[i]; i++) {
        info->iProduct[i] = (wchar_t)name[i];
    }
    return ESP_OK;
}

static esp_err_t msc_host_vfs_register(msc_host_device_handle_t dev, const char *path,
                                       const esp_vfs_fat_mount_config_t *config, msc_host_vfs_handle_t *out)
{
    CHECK(dev && !strcmp(path, USBH_DRIVE_PATH) && !config->format_if_mount_failed && !lock_held);
    if (leaves_during_register) {
        leave(leaves_during_register);
    }
    if (register_result != ESP_OK) {
        return register_result;
    }
    *out = &volume;
    return ESP_OK;
}

static esp_err_t msc_host_vfs_unregister(msc_host_vfs_handle_t vfs) { CHECK(vfs == &volume); unregisters++; return ESP_OK; }

static esp_err_t esp_vfs_fat_info(const char *path, uint64_t *total, uint64_t *free_bytes)
{
    CHECK(!strcmp(path, USBH_DRIVE_PATH));
    *total = 64ull << 20;
    *free_bytes = 16ull << 20;
    return ESP_OK;
}

static void usbh_utf16(const uint16_t *w, int n, char *out, size_t cap)
{
    size_t k = 0;
    for (; k + 1 < cap && (int)k < n; k++) {
        out[k] = (char)w[k];
    }
    if (cap) {
        out[k] = 0;
    }
}

static void usbh_dev_update(uint8_t addr, uint32_t caps, app_dev_status_t status, app_dev_reason_t reason)
{
    CHECK(addr && caps == PCAP_DRIVE && !lock_held);
    (void)reason;
    last_status = (int)status;
}

@FUNCTIONS@

static void reset(const char *name)
{
    scenario = name;
    memset(&s, 0, sizeof(s));
    s.lock = &lock_held;
    s.io = &io_held;
    install_result = register_result = ESP_OK;
    leaves_during_install = leaves_during_register = 0;
    state_after_leaving = 0xff;
    last_status = -1;
    uninstalls = unregisters = 0;
}

int main(void)
{
    reset("install fails, then the drive leaves");
    install_result = ESP_FAIL;
    mount(5);
    CHECK(s.info.state == PDRV_ERROR && last_status == PDS_ERROR && !s.dev);
    uint16_t gen = s.info.gen;
    usbh_msc_gone(5);
    CHECK(s.info.state == PDRV_NONE && s.info.gen == (uint16_t)(gen + 1));
    usbh_msc_gone(5);
    CHECK(s.info.state == PDRV_NONE && s.info.gen == (uint16_t)(gen + 1));

    reset("the drive leaves while its install runs");
    install_result = ESP_FAIL;
    leaves_during_install = 5;
    mount(5);
    CHECK(state_after_leaving == PDRV_MOUNTING);
    CHECK(s.info.state == PDRV_NONE && !s.dev);
    gen = s.info.gen;
    usbh_msc_gone(5);
    CHECK(s.info.state == PDRV_NONE && s.info.gen == gen);

    reset("another device leaving keeps the error");
    install_result = ESP_FAIL;
    mount(5);
    usbh_msc_gone(6);
    CHECK(s.info.state == PDRV_ERROR);
    usbh_msc_gone(5);
    CHECK(s.info.state == PDRV_NONE);

    reset("the failed drive leaving later spares the next mount");
    install_result = ESP_FAIL;
    mount(5);
    install_result = ESP_OK;
    leaves_during_install = 5;
    mount(6);
    CHECK(state_after_leaving == PDRV_MOUNTING);
    CHECK(s.info.state == PDRV_READY && s.dev && s.addr == 6 && atomic_load(&s.mounted));
    usbh_msc_gone(5);
    CHECK(s.info.state == PDRV_READY && s.dev);

    reset("a mounted drive's removal comes from the driver");
    mount(5);
    CHECK(s.info.state == PDRV_READY && last_status == PDS_READY && atomic_load(&s.mounted));
    CHECK(!strcmp(s.info.name, "Drive") && s.info.total_mb == 64 && s.info.free_mb == 16);
    usbh_msc_gone(5);
    CHECK(s.info.state == PDRV_READY && s.dev);
    unmount(s.dev);
    CHECK(s.info.state == PDRV_NONE && !s.dev && !atomic_load(&s.mounted) && unregisters == 1 && uninstalls == 1);
    gen = s.info.gen;
    usbh_msc_gone(5);
    CHECK(s.info.state == PDRV_NONE && s.info.gen == gen);

    reset("an unreadable drive leaving after its install");
    register_result = ESP_FAIL;
    leaves_during_register = 5;
    mount(5);
    CHECK(state_after_leaving == PDRV_MOUNTING);
    CHECK(s.info.state == PDRV_UNSUPPORTED && last_status == PDS_UNSUPPORTED && s.dev && !atomic_load(&s.mounted));
    unmount(s.dev);
    CHECK(s.info.state == PDRV_NONE && !s.dev && unregisters == 0 && uninstalls == 1);

    scenario = "locks";
    CHECK(!lock_held && !io_held);
    puts("PASS actual usbh_msc drive state: a failed install clears when its device leaves, also during the "
         "install; other addresses, the next mount and mounted drives are unaffected");
    return 0;
}
'''


def main():
    source = SOURCE.read_text()
    state = re.search(r"^static struct \{\n.*?^\} s;\n", source, re.M | re.S)
    if not state:
        raise RuntimeError("Missing production drive state")
    controls = (
        ("removal-ignored", function(source, "usbh_msc_gone"),
         "void usbh_msc_gone(uint8_t addr)\n{\n    (void)addr;\n}\n", "install fails, then the drive leaves"),
        ("left-during-install-ignored", "s.info.state = s.install_addr == addr ? PDRV_ERROR : PDRV_NONE;",
         "s.info.state = PDRV_ERROR;", "the drive leaves while its install runs"),
        ("any-address", "    if (!s.dev && s.install_addr == addr) {",
         "    (void)addr;\n    if (!s.dev && s.install_addr) {", "another device leaving keeps the error"),
        ("cleared-while-mounting", "        if (s.info.state != PDRV_MOUNTING) {",
         "        if (1) {", "the drive leaves while its install runs"),
    )
    compiler = shlex.split(os.environ.get("CC") or (
        "/opt/homebrew/opt/llvm/bin/clang" if Path("/opt/homebrew/opt/llvm/bin/clang").exists()
        else shutil.which("clang") or "cc"))
    flags = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fno-omit-frame-pointer",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
             "-I" + str(ROOT / "components/usbh/include"), "-I" + str(ROOT / "components/app_types/include")]
    if sys.platform == "darwin":
        flags += ["-isysroot", subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()]

    def run(name, variant):
        directory = OUT / name
        directory.mkdir(parents=True, exist_ok=True)
        native = directory / "msc_state.c"
        native.write_text(HARNESS.replace("@STATE@", state.group(0)).replace(
            "@FUNCTIONS@", "\n".join(function(variant, name_) for name_ in FUNCTIONS)))
        binary = directory / "msc-state"
        subprocess.run([*compiler, *flags, str(native), "-o", str(binary)], check=True)
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
        log = result.stdout + result.stderr
        (directory / "run.log").write_text(log)
        return result.returncode, log

    code, log = run("actual", source)
    if code:
        raise SystemExit(log)
    print(log.strip())
    for name, old, new, journey in controls:
        if source.count(old) != 1:
            raise RuntimeError("Negative control %s no longer matches the source" % name)
        code, log = run(name, source.replace(old, new, 1))
        if not code or ("FAIL %s:" % journey) not in log:
            raise SystemExit("Negative control %s was not rejected by '%s':\n%s" % (name, journey, log))
        print("PASS negative control %s: %s" % (name, log.strip().splitlines()[0]))


if __name__ == "__main__":
    main()
