#!/usr/bin/env python3
"""MIDI/XInput teardown with transfers in flight, with the actual drivers, on_gone() and reap_closing()."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / "build-test/vendor-teardown"
USBH = ROOT / "components/usbh"
SOURCES = {"midi": USBH / "usbh_midi.c", "xinput": USBH / "usbh_xinput.c", "core": USBH / "usbh_core.c"}


def function(source, name):
    found = re.search(r"^(?:static )?(?:[\w*]+\s+)+%s\([^;]*?\)\s*\{" % re.escape(name), source, re.M)
    if not found:
        raise RuntimeError("Missing production function " + name)
    depth, at = 1, found.end()
    while depth:
        depth += (source[at] == "{") - (source[at] == "}")
        at += 1
    return source[found.start():at] + "\n"


def driver(source):
    marker = '#include "usbh_priv.h"\n'
    if source.count(marker) != 1:
        raise RuntimeError("Missing the usbh_priv.h include of a driver")
    return source.split(marker, 1)[1]


HARNESS = r'''
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_types.h"

static const char *scenario = "setup";
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            printf("FAIL %s: %s (line %d)\n", scenario, #cond, __LINE__); \
            exit(1);                                                      \
        }                                                                 \
    } while (0)

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
static void log_line(const char *tag, const char *format, ...) { (void)tag; (void)format; }
#define ESP_LOGI(tag, ...) log_line(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) log_line(tag, __VA_ARGS__)
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(mux) ((void)(mux))
#define portEXIT_CRITICAL(mux) ((void)(mux))
static int64_t now_us;
static int64_t esp_timer_get_time(void) { return now_us; }

@CLASSES@

/* The USB host library as the monitor client sees it: a transfer is in flight until its callback has
 * returned, an interface with a transfer in flight cannot be released, a device with a claimed
 * interface cannot be closed, and a transfer in flight must not be freed. */
enum { USB_B_DESCRIPTOR_TYPE_INTERFACE = 4, USB_B_DESCRIPTOR_TYPE_ENDPOINT = 5 };
typedef enum {
    USB_TRANSFER_STATUS_COMPLETED,
    USB_TRANSFER_STATUS_ERROR,
    USB_TRANSFER_STATUS_TIMED_OUT,
    USB_TRANSFER_STATUS_CANCELED,
    USB_TRANSFER_STATUS_STALL,
    USB_TRANSFER_STATUS_OVERFLOW,
    USB_TRANSFER_STATUS_SKIPPED,
    USB_TRANSFER_STATUS_NO_DEVICE,
} usb_transfer_status_t;
typedef struct client { int unused; } *usb_host_client_handle_t;
typedef struct device {
    bool open;
    uint32_t claimed; /* bit per interface number */
    uint8_t iface_of_ep[256];
} *usb_device_handle_t;
typedef struct usb_transfer_s usb_transfer_t;
struct usb_transfer_s {
    uint8_t *data_buffer;
    int num_bytes, actual_num_bytes;
    usb_device_handle_t device_handle;
    uint8_t bEndpointAddress;
    usb_transfer_status_t status;
    void (*callback)(usb_transfer_t *transfer);
    void *context;
};
typedef struct __attribute__((packed)) {
    uint8_t bLength, bDescriptorType;
    uint16_t wTotalLength;
    uint8_t bNumInterfaces, bConfigurationValue, iConfiguration, bmAttributes, bMaxPower;
} usb_config_desc_t;
typedef struct { uint16_t idVendor, idProduct; } usb_device_desc_t;

typedef struct {
    usb_transfer_t transfer; /* first, so a transfer pointer is its urb */
    bool in_flight, retired, in_callback, freed;
    usb_transfer_status_t retired_status;
    uint8_t buffer[64];
} urb_t;

static struct client monitor;
static struct device devices[4];
static urb_t urbs[16];
static int urb_count, frees, closes, release_refusals, emitted;
static bool flush_retires;

static urb_t *urb_of(usb_transfer_t *transfer) { return (urb_t *)transfer; }

static esp_err_t usb_host_transfer_alloc(size_t size, int isoc_packets, usb_transfer_t **out)
{
    CHECK(size <= sizeof(urbs[0].buffer) && !isoc_packets && urb_count < 16);
    urb_t *urb = &urbs[urb_count++];
    urb->transfer.data_buffer = urb->buffer;
    *out = &urb->transfer;
    return ESP_OK;
}

static esp_err_t usb_host_transfer_free(usb_transfer_t *transfer)
{
    if (!transfer) {
        return ESP_OK;
    }
    urb_t *urb = urb_of(transfer);
    CHECK(!urb->freed && !urb->in_flight && !urb->retired);
    urb->freed = true;
    frees++;
    return ESP_OK;
}

static esp_err_t usb_host_transfer_submit(usb_transfer_t *transfer)
{
    urb_t *urb = urb_of(transfer);
    CHECK(!urb->freed && !urb->in_flight && !urb->retired && transfer->device_handle->open);
    urb->in_flight = true;
    return ESP_OK;
}

/* Done, flushed or the device gone: the callback runs in the next usb_host_client_handle_events(). */
static void retire(usb_transfer_t *transfer, usb_transfer_status_t status)
{
    urb_t *urb = urb_of(transfer);
    CHECK(urb->in_flight);
    urb->in_flight = false;
    urb->retired = true;
    urb->retired_status = status;
}

static void handle_events(void)
{
    for (int i = 0; i < urb_count; i++) {
        urb_t *urb = &urbs[i];
        if (urb->retired) {
            urb->retired = false;
            urb->in_callback = true;
            urb->transfer.status = urb->retired_status;
            urb->transfer.actual_num_bytes = urb->retired_status == USB_TRANSFER_STATUS_COMPLETED ? 4 : 0;
            urb->transfer.callback(&urb->transfer);
            urb->in_callback = false;
        }
    }
}

static bool in_flight_on(usb_device_handle_t dev, uint8_t iface)
{
    for (int i = 0; i < urb_count; i++) {
        const urb_t *urb = &urbs[i];
        if ((urb->in_flight || urb->retired || urb->in_callback) && urb->transfer.device_handle == dev &&
                dev->iface_of_ep[urb->transfer.bEndpointAddress] == iface) {
            return true;
        }
    }
    return false;
}

static esp_err_t usb_host_interface_claim(usb_host_client_handle_t client, usb_device_handle_t dev, uint8_t iface,
                                          uint8_t alt)
{
    CHECK(client == &monitor && dev->open && !alt && !(dev->claimed & 1u << iface));
    dev->claimed |= 1u << iface;
    return ESP_OK;
}

static esp_err_t usb_host_interface_release(usb_host_client_handle_t client, usb_device_handle_t dev, uint8_t iface)
{
    CHECK(client == &monitor && dev->open);
    if (!(dev->claimed & 1u << iface)) {
        return ESP_ERR_NOT_FOUND;
    }
    if (in_flight_on(dev, iface)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (release_refusals) {
        release_refusals--;
        return ESP_ERR_INVALID_STATE;
    }
    dev->claimed &= ~(1u << iface);
    return ESP_OK;
}

static esp_err_t usb_host_device_close(usb_host_client_handle_t client, usb_device_handle_t dev)
{
    CHECK(client == &monitor && dev->open);
    if (dev->claimed) {
        return ESP_ERR_INVALID_STATE;
    }
    dev->open = false;
    closes++;
    return ESP_OK;
}

static esp_err_t usb_host_endpoint_halt(usb_device_handle_t dev, uint8_t ep)
{
    CHECK(dev->open && ep);
    return ESP_OK;
}

static esp_err_t usb_host_endpoint_flush(usb_device_handle_t dev, uint8_t ep)
{
    CHECK(dev->open && ep);
    for (int i = 0; i < urb_count && flush_retires; i++) {
        if (urbs[i].in_flight && urbs[i].transfer.device_handle == dev && urbs[i].transfer.bEndpointAddress == ep) {
            retire(&urbs[i].transfer, USB_TRANSFER_STATUS_CANCELED);
        }
    }
    return ESP_OK;
}

static void usbh_emit(const app_input_t *ev)
{
    CHECK(ev);
    emitted++;
}

@PROTOTYPES@

#define TAG midi_tag
#define find midi_find
#define in_cb midi_in_cb
@MIDI@
#undef TAG
#undef find
#undef in_cb

#define TAG xpad_tag
#define find xpad_find
#define in_cb xpad_in_cb
@XINPUT@
#undef TAG
#undef find
#undef in_cb

@CORE_STATE@
static struct {
    slot_t dev[APP_DEVS];
    usb_host_client_handle_t client;
    uint16_t gen;
    policy_t pol;
    uint8_t fs_tries;
    bool fs_failed;
} s;
static const char *TAG = "usbh";
static int lock_depth;
static void usbh_lock(void) { CHECK(!lock_depth); lock_depth++; }
static void usbh_unlock(void) { CHECK(lock_depth == 1); lock_depth--; }
static void usbh_uvc_gone(uint8_t addr) { CHECK(addr); }
static void usbh_uac_gone(uint8_t addr) { CHECK(addr); }
static void usbh_msc_gone(uint8_t addr) { CHECK(addr); }

@CORE@

static const uint8_t midi_config[] = {
    9, 2, 25, 0, 1, 1, 0, 0x80, 50,
    9, 4, 1, 0, 1, UC_AUDIO, 0x03, 0, 0, /* MIDIStreaming interface 1 */
    7, 5, 0x81, 0x02, 64, 0, 0,          /* bulk IN */
};
static const uint8_t pad_config[] = {
    9, 2, 32, 0, 1, 1, 0, 0x80, 250,
    9, 4, 0, 0, 2, UC_VENDOR, 0x5d, 0x01, 0, /* Xbox 360 interface 0 */
    7, 5, 0x81, 0x03, 32, 0, 4,              /* interrupt IN */
    7, 5, 0x02, 0x03, 32, 0, 8,              /* interrupt OUT */
};
static const uint8_t combo_config[] = {
    9, 2, 48, 0, 2, 1, 0, 0x80, 250,
    9, 4, 0, 0, 2, UC_VENDOR, 0x5d, 0x01, 0,
    7, 5, 0x81, 0x03, 32, 0, 4,
    7, 5, 0x02, 0x03, 32, 0, 8,
    9, 4, 1, 0, 1, UC_AUDIO, 0x03, 0, 0,
    7, 5, 0x83, 0x02, 64, 0, 0,
};
static const usb_device_desc_t descriptor = {0x045e, 0x028e};
#define CONFIG(bytes) ((const usb_config_desc_t *)(bytes))

/* A device the monitor client opened, in the table as on_new() leaves it. */
static usb_device_handle_t open_device(int index, uint8_t addr, const uint8_t *config)
{
    usb_device_handle_t dev = &devices[index];
    memset(dev, 0, sizeof(*dev));
    memset(dev->iface_of_ep, 0xff, sizeof(dev->iface_of_ep));
    dev->open = true;
    int total = config[2] | config[3] << 8, iface = 0xff;
    for (int off = 0; off + 2 <= total && config[off] >= 2; off += config[off]) {
        if (config[off + 1] == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            iface = config[off + 2];
        } else if (config[off + 1] == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
            dev->iface_of_ep[config[off + 2]] = (uint8_t)iface;
        }
    }
    for (int i = 0; i < APP_DEVS; i++) {
        if (!s.dev[i].used) {
            s.dev[i] = (slot_t){.used = true, .h = dev, .d = {.addr = addr}};
            return dev;
        }
    }
    CHECK(false);
    return NULL;
}

static void reset(const char *name)
{
    scenario = name;
    memset(&s, 0, sizeof(s));
    s.client = &monitor;
    memset(s_m, 0, sizeof(s_m));
    memset(s_x, 0, sizeof(s_x));
    memset(urbs, 0, sizeof(urbs));
    urb_count = frees = closes = release_refusals = emitted = 0;
    flush_retires = true;
}

int main(void)
{
    CHECK((size_t)midi_config[2] == sizeof(midi_config) && (size_t)pad_config[2] == sizeof(pad_config) &&
          (size_t)combo_config[2] == sizeof(combo_config));

    reset("a MIDI device leaving after its transfer returned closes on the next pass");
    usb_device_handle_t dev = open_device(0, 1, midi_config);
    CHECK(usbh_midi_attach(&monitor, dev, 1, CONFIG(midi_config)));
    usb_transfer_t *in = s_m[0].in;
    CHECK(urb_of(in)->in_flight && dev->claimed == 1u << 1);
    retire(in, USB_TRANSFER_STATUS_NO_DEVICE);
    handle_events();
    on_gone(dev);
    CHECK(s.dev[0].closing && !closes);
    reap_closing();
    CHECK(!s.dev[0].used && closes == 1 && !dev->claimed && urb_of(in)->freed && !s_m[0].used);

    reset("a MIDI device gone before its transfer returns closes once it does");
    dev = open_device(0, 1, midi_config);
    CHECK(usbh_midi_attach(&monitor, dev, 1, CONFIG(midi_config)));
    in = s_m[0].in;
    on_gone(dev);
    CHECK(urb_of(in)->retired);
    reap_closing();
    CHECK(s.dev[0].closing && !closes && dev->claimed && !urb_of(in)->freed && s_m[0].used);
    handle_events();
    reap_closing();
    CHECK(!s.dev[0].used && closes == 1 && urb_of(in)->freed && !s_m[0].used);

    reset("a MIDI transfer that does not return keeps its device open and its slot");
    flush_retires = false;
    dev = open_device(0, 1, midi_config);
    CHECK(usbh_midi_attach(&monitor, dev, 1, CONFIG(midi_config)));
    in = s_m[0].in;
    memcpy(in->data_buffer, (const uint8_t[]){0x09, 0x90, 60, 100}, 4);
    on_gone(dev);
    for (int pass = 0; pass < 300; pass++) {
        now_us += 20000;
        handle_events();
        reap_closing();
    }
    CHECK(s.dev[0].closing && !closes && dev->claimed && !urb_of(in)->freed && s_m[0].used);
    usb_device_handle_t next = open_device(1, 2, midi_config);
    CHECK(usbh_midi_attach(&monitor, next, 2, CONFIG(midi_config)) && s_m[1].addr == 2);
    usb_device_handle_t third = open_device(2, 3, midi_config);
    CHECK(!usbh_midi_attach(&monitor, third, 3, CONFIG(midi_config)) && !third->claimed);
    retire(in, USB_TRANSFER_STATUS_COMPLETED);
    handle_events();
    CHECK(!emitted && s_m[1].busy && !s_m[1].gone && urb_of(s_m[1].in)->in_flight);
    reap_closing();
    CHECK(!s.dev[0].used && closes == 1 && urb_of(in)->freed && !s_m[0].used && s_m[1].used);

    reset("an Xbox pad waits for both of its transfers");
    flush_retires = false;
    dev = open_device(0, 4, pad_config);
    CHECK(usbh_xinput_attach(&monitor, dev, 4, &descriptor, CONFIG(pad_config)));
    usb_transfer_t *pad_in = s_x[0].in, *pad_out = s_x[0].out;
    CHECK(urb_of(pad_in)->in_flight && urb_of(pad_out)->in_flight && dev->claimed == 1u);
    on_gone(dev);
    reap_closing();
    retire(pad_out, USB_TRANSFER_STATUS_NO_DEVICE);
    handle_events();
    reap_closing();
    CHECK(s.dev[0].closing && !closes && dev->claimed && !urb_of(pad_in)->freed && !urb_of(pad_out)->freed);
    retire(pad_in, USB_TRANSFER_STATUS_NO_DEVICE);
    handle_events();
    reap_closing();
    CHECK(!s.dev[0].used && closes == 1 && urb_of(pad_in)->freed && urb_of(pad_out)->freed && !s_x[0].used);

    reset("a pad with MIDI closes after both drivers let go");
    flush_retires = false;
    dev = open_device(0, 5, combo_config);
    CHECK(usbh_xinput_attach(&monitor, dev, 5, &descriptor, CONFIG(combo_config)));
    CHECK(usbh_midi_attach(&monitor, dev, 5, CONFIG(combo_config)) && dev->claimed == 3u);
    pad_in = s_x[0].in;
    pad_out = s_x[0].out;
    in = s_m[0].in;
    on_gone(dev);
    retire(pad_in, USB_TRANSFER_STATUS_NO_DEVICE);
    retire(pad_out, USB_TRANSFER_STATUS_NO_DEVICE);
    handle_events();
    reap_closing();
    CHECK(s.dev[0].closing && !closes && dev->claimed == 1u << 1 && !s_x[0].used && s_m[0].used);
    retire(in, USB_TRANSFER_STATUS_NO_DEVICE);
    handle_events();
    reap_closing();
    CHECK(!s.dev[0].used && closes == 1 && !dev->claimed && frees == 3);

    reset("an interface release the host library refuses is retried");
    dev = open_device(0, 1, midi_config);
    CHECK(usbh_midi_attach(&monitor, dev, 1, CONFIG(midi_config)));
    in = s_m[0].in;
    retire(in, USB_TRANSFER_STATUS_NO_DEVICE);
    handle_events();
    on_gone(dev);
    release_refusals = 1;
    reap_closing();
    CHECK(s.dev[0].closing && !closes && dev->claimed && !urb_of(in)->freed && s_m[0].used);
    reap_closing();
    CHECK(!s.dev[0].used && closes == 1 && urb_of(in)->freed && !s_m[0].used);

    reset("a close the host library refuses is retried");
    dev = open_device(0, 1, midi_config);
    CHECK(usbh_midi_attach(&monitor, dev, 1, CONFIG(midi_config)));
    CHECK(usb_host_interface_claim(&monitor, dev, 2, 0) == ESP_OK); /* another interface the client holds */
    in = s_m[0].in;
    retire(in, USB_TRANSFER_STATUS_NO_DEVICE);
    handle_events();
    on_gone(dev);
    reap_closing();
    CHECK(s.dev[0].used && s.dev[0].closing && !closes && dev->open && !s_m[0].used);
    CHECK(usb_host_interface_release(&monitor, dev, 2) == ESP_OK);
    reap_closing();
    CHECK(!s.dev[0].used && closes == 1 && !dev->open);

    scenario = "locks";
    CHECK(!lock_depth);
    puts("PASS actual MIDI/XInput teardown: a device that left stays open, with its driver slots, until every "
         "transfer is back and every interface released, then closes once");
    return 0;
}
'''


def main():
    sources = {key: path.read_text() for key, path in SOURCES.items()}
    priv = (USBH / "usbh_priv.h").read_text()
    classes = "\n".join(re.findall(r"^#define UC_\w+ \w+$", priv, re.M))
    prototypes = "\n".join(re.findall(r"^(?:bool|void) usbh_(?:xinput|midi)_\w+\([^;]*\);", priv, re.M))
    finish_midi = ("    if (m->busy || usb_host_interface_release(m->client, m->dev, m->iface) != ESP_OK) {\n"
                   "        return false;\n    }\n")
    finish_xinput = ("    if (x->in_busy || x->out_busy || usb_host_interface_release(x->client, x->dev, x->iface) != ESP_OK) {\n"
                     "        return false;\n    }\n")
    controls = (
        ("close-unchecked", "core",
         "        if (usbh_xinput_finish(sl->d.addr) && usbh_midi_finish(sl->d.addr) &&\n"
         "                usb_host_device_close(s.client, sl->h) == ESP_OK) {\n",
         "        if (usbh_xinput_finish(sl->d.addr) && usbh_midi_finish(sl->d.addr)) {\n"
         "            usb_host_device_close(s.client, sl->h);\n",
         "a close the host library refuses is retried"),
        ("midi-freed-in-flight", "midi", finish_midi,
         "    usb_host_interface_release(m->client, m->dev, m->iface);\n",
         "a MIDI device gone before its transfer returns closes once it does"),
        ("xinput-freed-in-flight", "xinput", finish_xinput,
         "    usb_host_interface_release(x->client, x->dev, x->iface);\n",
         "an Xbox pad waits for both of its transfers"),
        ("release-unchecked", "midi", finish_midi,
         "    if (m->busy) {\n        return false;\n    }\n"
         "    usb_host_interface_release(m->client, m->dev, m->iface);\n",
         "an interface release the host library refuses is retried"),
    )
    compiler = shlex.split(os.environ.get("CC") or (
        "/opt/homebrew/opt/llvm/bin/clang" if Path("/opt/homebrew/opt/llvm/bin/clang").exists()
        else shutil.which("clang") or "cc"))
    flags = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fno-omit-frame-pointer",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
             "-I" + str(ROOT / "components/app_types/include")]
    if sys.platform == "darwin":
        flags += ["-isysroot", subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()]

    def run(name, variant):
        core = variant["core"]
        directory = OUT / name
        directory.mkdir(parents=True, exist_ok=True)
        native = directory / "vendor_teardown.c"
        native.write_text(HARNESS.replace("@CLASSES@", classes).replace("@PROTOTYPES@", prototypes)
                          .replace("@MIDI@", driver(variant["midi"])).replace("@XINPUT@", driver(variant["xinput"]))
                          .replace("@CORE_STATE@", core[core.index("typedef struct {"):core.index("static struct {")])
                          .replace("@CORE@", function(core, "on_gone") + function(core, "reap_closing")))
        binary = directory / "vendor-teardown"
        subprocess.run([*compiler, *flags, str(native), "-o", str(binary)], check=True)
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
        log = result.stdout + result.stderr
        (directory / "run.log").write_text(log)
        return result.returncode, log

    code, log = run("actual", sources)
    if code:
        raise SystemExit(log)
    print(log.strip())
    for name, key, old, new, journey in controls:
        if sources[key].count(old) != 1:
            raise RuntimeError("Negative control %s no longer matches the source" % name)
        code, log = run(name, {**sources, key: sources[key].replace(old, new, 1)})
        if not code or ("FAIL %s:" % journey) not in log:
            raise SystemExit("Negative control %s was not rejected by '%s':\n%s" % (name, journey, log))
        print("PASS negative control %s: %s" % (name, log.strip().splitlines()[0]))


if __name__ == "__main__":
    main()
