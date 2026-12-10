#!/usr/bin/env python3
"""Exercise actual stock/generated MSC transfers with virtual-time USB completion."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / "build-test/msc-timeout"
SOURCE = ROOT / "managed_components/espressif__usb_host_msc/src/msc_host.c"
PATCHER = ROOT / "components/usbh/tools/patch_msc_bulk_timeout.py"
FUNCTIONS = ("transfer_callback", "wait_for_transfer_done", "msc_bulk_transfer", "msc_control_transfer")


def function(source, name):
    found = re.search(r"^(?:static )?(?:[\w*]+\s+)+%s\([^;]*?\)\s*\{" % re.escape(name), source, re.M)
    if not found:
        raise RuntimeError("Missing production MSC function " + name)
    depth, at = 1, found.end()
    while depth:
        depth += (source[at] == "{") - (source[at] == "}")
        at += 1
    return source[found.start():at] + "\n"


HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
typedef int BaseType_t;
typedef uint32_t TickType_t;
typedef enum { USB_TRANSFER_STATUS_COMPLETED, USB_TRANSFER_STATUS_CANCELED,
               USB_TRANSFER_STATUS_TIMED_OUT, USB_TRANSFER_STATUS_STALL } usb_transfer_status_t;
typedef struct usb_transfer usb_transfer_t;
struct usb_transfer {
    uint8_t *data_buffer;
    size_t data_buffer_size, num_bytes, actual_num_bytes;
    void *device_handle, *context;
    uint8_t bEndpointAddress;
    uint32_t timeout_ms;
    usb_transfer_status_t status;
    void (*callback)(usb_transfer_t *);
};
typedef enum { MSC_EP_OUT, MSC_EP_IN } msc_endpoint_t;
typedef struct {
    void *transfer_done, *handle;
    usb_transfer_t *xfer;
    struct { uint16_t bulk_in_mps; uint8_t bulk_in_ep, bulk_out_ep; } config;
} msc_device_t;
static struct { void *client_handle; } driver = {.client_handle = &driver};
#define s_msc_driver (&driver)
#define ESP_OK 0
#define ESP_ERR_INVALID_SIZE 1
#define ESP_ERR_MSC_STALL 2
#define ESP_ERR_MSC_INTERNAL 3
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define portMAX_DELAY UINT32_MAX
#define ESP_LOGE(...) ((void)0)
#define MSC_RETURN_ON_ERROR(call) do { esp_err_t e = (call); if (e != ESP_OK) return e; } while (0)

static usb_transfer_t *pending;
static uint32_t complete_after_ms, elapsed_ms, finite_wait_ms, submitted_timeout;
static unsigned submissions, halts, flushes, clears, cleanup_waits;
static bool token;

static size_t usb_round_up_to_mps(size_t bytes, size_t mps)
{ return (bytes + mps - 1) / mps * mps; }
static BaseType_t xSemaphoreGive(void *semaphore)
{ assert(semaphore); token = true; return pdTRUE; }
static BaseType_t xSemaphoreTake(void *semaphore, TickType_t timeout)
{
    assert(semaphore);
    if (timeout == portMAX_DELAY) {
        ++cleanup_waits;
        assert(token); /* HCD flush has delivered its cancellation callback. */
    } else {
        finite_wait_ms = timeout;
        if (pending && complete_after_ms <= timeout) {
            elapsed_ms += complete_after_ms;
            usb_transfer_t *done = pending;
            pending = NULL;
            done->status = USB_TRANSFER_STATUS_COMPLETED;
            done->actual_num_bytes = done->bEndpointAddress & 0x80 ? 13 : done->num_bytes;
            if (done->bEndpointAddress & 0x80) memset(done->data_buffer, 0x53, 13);
            done->callback(done);
        } else {
            elapsed_ms += timeout;
            return 0;
        }
    }
    assert(token);
    token = false;
    return pdTRUE;
}
static esp_err_t usb_host_endpoint_halt(void *handle, uint8_t endpoint)
{ assert(handle && endpoint <= 0x81); ++halts; return ESP_OK; }
static esp_err_t usb_host_endpoint_flush(void *handle, uint8_t endpoint)
{
    assert(handle && pending && pending->bEndpointAddress == endpoint);
    ++flushes;
    usb_transfer_t *cancelled = pending;
    pending = NULL;
    cancelled->status = USB_TRANSFER_STATUS_CANCELED;
    cancelled->callback(cancelled);
    return ESP_OK;
}
static esp_err_t usb_host_endpoint_clear(void *handle, uint8_t endpoint)
{ assert(handle && endpoint <= 0x81); ++clears; return ESP_OK; }
static esp_err_t usb_host_transfer_submit(usb_transfer_t *transfer)
{
    assert(!pending && !token);
    pending = transfer;
    submitted_timeout = transfer->timeout_ms;
    ++submissions;
    return ESP_OK;
}
static esp_err_t usb_host_transfer_submit_control(void *client, usb_transfer_t *transfer)
{ assert(client == driver.client_handle && transfer->bEndpointAddress == 0); return usb_host_transfer_submit(transfer); }
static esp_err_t usb_host_transfer_free(usb_transfer_t *transfer)
{ free(transfer->data_buffer); free(transfer); return ESP_OK; }
static esp_err_t usb_host_transfer_alloc(size_t bytes, int flags, usb_transfer_t **out)
{
    assert(flags == 0);
    *out = calloc(1, sizeof(**out));
    assert(*out);
    (*out)->data_buffer = calloc(1, bytes);
    assert((*out)->data_buffer);
    (*out)->data_buffer_size = bytes;
    return ESP_OK;
}

@FUNCTIONS@

static void reset(uint32_t delay)
{
    assert(!pending && !token);
    complete_after_ms = delay;
    elapsed_ms = finite_wait_ms = submitted_timeout = 0;
    submissions = halts = flushes = clears = cleanup_waits = 0;
}
static void verify(uint32_t timeout, uint32_t elapsed, bool cancelled)
{
    assert(submitted_timeout == timeout && finite_wait_ms == timeout && elapsed_ms == elapsed);
    assert(submissions == 1 && !pending && !token);
    assert(halts == cancelled && flushes == cancelled && clears == cancelled && cleanup_waits == cancelled);
}
int main(void)
{
    msc_device_t device = {.transfer_done = &device, .handle = &device,
        .config = {.bulk_in_mps = 512, .bulk_in_ep = 0x81, .bulk_out_ep = 0x01}};
    assert(usb_host_transfer_alloc(512, 0, &device.xfer) == ESP_OK);
    uint8_t data[512] = {0};

    /* Reproduce the real retained-NAND CSW completion at 10.342 seconds. */
    reset(10342);
    assert(stock_msc_bulk_transfer(&device, data, 13, MSC_EP_IN) == ESP_ERR_MSC_INTERNAL);
    verify(5000, 5000, true);
    reset(10342);
    assert(msc_bulk_transfer(&device, data, 13, MSC_EP_IN) == ESP_OK && data[0] == 0x53);
    verify(30000, 10342, false);

    /* The same bulk policy applies to OUT payloads; it never becomes infinite. */
    reset(10342);
    assert(msc_bulk_transfer(&device, data, sizeof(data), MSC_EP_OUT) == ESP_OK);
    assert(!memcmp(device.xfer->data_buffer, data, sizeof(data)));
    verify(30000, 10342, false);
    reset(UINT32_MAX);
    assert(msc_bulk_transfer(&device, data, 13, MSC_EP_IN) == ESP_ERR_MSC_INTERNAL);
    verify(30000, 30000, true);

    /* Neither implementation changes the independent control-transfer timeout. */
    reset(10342);
    assert(stock_msc_control_transfer(&device, 8) == ESP_ERR_MSC_INTERNAL);
    verify(5000, 5000, true);
    reset(10342);
    assert(msc_control_transfer(&device, 8) == ESP_ERR_MSC_INTERNAL);
    verify(5000, 5000, true);
    assert(usb_host_transfer_free(device.xfer) == ESP_OK);
    puts("PASS actual MSC transfers: stock 5 s cancels 10342 ms completion; generated 30 s succeeds; stuck bulk cancels at 30 s; control stays 5 s");
    return 0;
}
'''


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    generated_path = OUT / "msc_host.c"
    subprocess.run([sys.executable, str(PATCHER), str(SOURCE), str(generated_path)], check=True)
    original, generated = SOURCE.read_text(), generated_path.read_text()
    if generated.count("    xfer->timeout_ms = 30000;") != 1 or generated.replace(
            "    xfer->timeout_ms = 30000;", "    xfer->timeout_ms = 5000;", 1) != original:
        raise RuntimeError("MSC generation changed more than the bulk timeout")
    if "#define WAIT_FOR_READY_TIMEOUT_MS 5000\n" not in generated:
        raise RuntimeError("MSC ready-state timeout changed")
    stock = "\n".join(function(original, name) for name in FUNCTIONS)
    for name in FUNCTIONS:
        stock = re.sub(r"\b" + name + r"\b", "stock_" + name, stock)
    fixed = "\n".join(function(generated, name) for name in FUNCTIONS)
    native = OUT / "msc_timeout.c"
    native.write_text(HARNESS.replace("@FUNCTIONS@", stock + "\n" + fixed))
    compiler = shlex.split(os.environ.get("CC") or (
        "/opt/homebrew/opt/llvm/bin/clang" if Path("/opt/homebrew/opt/llvm/bin/clang").exists()
        else shutil.which("clang") or "cc"))
    flags = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fno-omit-frame-pointer",
             "-fsanitize=address,undefined"]
    if sys.platform == "darwin":
        flags += ["-isysroot", subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()]
    binary = OUT / "msc-timeout"
    subprocess.run([*compiler, *flags, str(native), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
