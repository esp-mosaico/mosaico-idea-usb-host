// SPDX-License-Identifier: Apache-2.0
// USB Host data model shared by the UI, the USB host and the board services:
// devices, the snapshot the UI draws from, and input events.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_DEVS 8
#define APP_NAME_MAX 32
#define APP_FILE_NAME 64
#define APP_FILES 64
#define APP_PATH_MAX 160
#define APP_TEXT_MAX 4096
#define APP_APS 12
#define APP_PASS_MAX 64
#define APP_WAVE 40

typedef enum { APP_LANG_EN = 0, APP_LANG_ZH = 1 } app_lang_t;

/* ---- devices ----------------------------------------------------------------- */
typedef enum {
    PK_NONE = 0,
    PK_KEYBOARD,
    PK_MOUSE,
    PK_GAMEPAD,
    PK_CAMERA,
    PK_AUDIO,
    PK_DRIVE,
    PK_MIDI,
    PK_HUB,
    PK_OTHER,
    PK__COUNT,
} app_kind_t;

typedef enum { PSP_LOW = 0, PSP_FULL, PSP_HIGH } app_speed_t;

typedef enum {
    PDS_READY = 0, /* its function is running */
    PDS_STARTING,
    PDS_UNSUPPORTED, /* enumerated, but USB Host has no driver for what it is */
    PDS_ERROR,
} app_dev_status_t;

/* Why a device is not ready (shown in plain words by the inspector). */
typedef enum {
    PDR_NONE = 0,
    PDR_UAC2,      /* USB Audio 2.0 only; USB Host speaks UAC 1.0 */
    PDR_NO_MJPEG,  /* camera without an MJPEG or YUY2 format */
    PDR_FS_ONLY,   /* behind a hub: the bus switched to Full-speed */
    PDR_FILESYSTEM,/* drive without FAT/exFAT */
    PDR_CLASS,     /* a class USB Host does not drive (printer, CDC, vendor) */
    PDR_POWER,     /* asks for more current than the port supplies */
    PDR_DRIVER,    /* the class driver refused it */
} app_dev_reason_t;

/* Capabilities found in its descriptors. */
enum {
    PCAP_KEYS = 1u << 0,
    PCAP_POINTER = 1u << 1,
    PCAP_WHEEL = 1u << 2,
    PCAP_MEDIA = 1u << 3,
    PCAP_PAD = 1u << 4,
    PCAP_RUMBLE = 1u << 5,
    PCAP_DIAL = 1u << 6,
    PCAP_TOUCH = 1u << 7,
    PCAP_CAM = 1u << 8,
    PCAP_MIC = 1u << 9,
    PCAP_SPK = 1u << 10,
    PCAP_DRIVE = 1u << 11,
    PCAP_MIDI = 1u << 12,
    PCAP_VOLUME = 1u << 13,
    PCAP_LEDS = 1u << 14,
    PCAP_HUB = 1u << 15,
};

typedef struct {
    uint8_t addr;
    uint8_t kind;     /* app_kind_t: what USB Host uses it as */
    uint8_t speed;    /* app_speed_t */
    uint8_t status;   /* app_dev_status_t */
    uint8_t reason;   /* app_dev_reason_t */
    uint8_t hub_port; /* 0: on the board's port */
    uint8_t n_ifaces;
    uint8_t n_classes;
    uint8_t classes[6]; /* distinct interface classes */
    uint16_t vid, pid;
    uint16_t ma;      /* bMaxPower in mA */
    uint16_t bcd_usb;
    uint32_t caps;    /* PCAP_* */
    char name[APP_NAME_MAX];
    char maker[24];
} app_dev_t;

typedef enum {
    PB_OFF = 0,    /* host stack not running */
    PB_IDLE,       /* nothing plugged in */
    PB_HIGH,       /* High-speed bus */
    PB_FULL,       /* Full-speed bus (hub with slow devices) */
    PB_SWITCHING,  /* restarting the bus in another speed */
} app_bus_t;

/* ---- files -------------------------------------------------------------------- */
typedef enum { PM_PHOTO = 0, PM_REC, PM_NOTE, PM_LAPSE, PM__COUNT } app_media_t;
typedef enum { PFT_OTHER = 0, PFT_DIR, PFT_IMAGE, PFT_AUDIO, PFT_TEXT } app_file_type_t;

typedef struct {
    char name[APP_FILE_NAME];
    uint32_t size;  /* bytes; PFT_DIR: entries if known; PM_LAPSE: frames; PM_REC: milliseconds */
    uint32_t mtime; /* seconds since 1970, 0 unknown */
    uint8_t type;   /* app_file_type_t */
} app_file_t;

/* ---- Wi-Fi -------------------------------------------------------------------- */
typedef struct {
    char ssid[33];
    int8_t rssi;
    bool open;
} app_ap_t;

typedef enum { PJ_IDLE = 0, PJ_TRYING, PJ_JOINED, PJ_FAILED } app_join_t;
typedef enum { PJF_NONE = 0, PJF_PASSWORD, PJF_NOT_FOUND, PJF_OTHER } app_join_fail_t;

/* ---- snapshot: everything the UI shows, read every tick ------------------------- */
typedef enum { PCAM_NONE = 0, PCAM_STARTING, PCAM_LIVE, PCAM_ERROR } app_cam_state_t;
typedef enum { PDRV_NONE = 0, PDRV_MOUNTING, PDRV_READY, PDRV_UNSUPPORTED, PDRV_ERROR } app_drive_state_t;
typedef enum { PSRC_BOARD = 0, PSRC_USB } app_route_t;
typedef enum { PCOPY_IDLE = 0, PCOPY_RUNNING, PCOPY_DONE, PCOPY_FAILED } app_copy_t;
typedef enum { PW_SINE = 0, PW_SQUARE, PW_SAW, PW_TRIANGLE, PW__COUNT } app_wave_t;

typedef struct {
    /* bus */
    uint8_t bus; /* app_bus_t */
    uint8_t ndev;
    app_dev_t dev[APP_DEVS];
    uint16_t dev_gen; /* changes on every attach/detach */
    bool overcurrent;
    /* board */
    char device[20], firmware[32], clock[6];
    uint8_t brightness;
    uint8_t battery; /* % (0xFF: unknown) */
    bool charging;
    int16_t battery_ma; /* into the battery; negative while it supplies the board */
    /* Wi-Fi */
    char ssid[33], ip[16], join_ssid[33];
    bool wifi_connected, wifi_scanning;
    uint8_t scan_gen, join_gen, join, join_fail;
    /* NAND library */
    bool nand_ok;
    uint32_t nand_free_kb, nand_total_kb;
    uint16_t n_media[PM__COUNT];
    uint16_t media_gen; /* changes when a file is added or removed */
    uint16_t pic_gen;   /* a picture asked for earlier finished decoding */
    /* camera */
    uint8_t cam; /* app_cam_state_t */
    uint16_t cam_w, cam_h;
    uint8_t cam_fps, cam_streams, cam_stream;
    bool lapse_on;
    uint16_t lapse_frames;
    uint32_t cam_gen; /* new picture */
    /* audio */
    bool usb_mic, usb_spk;
    uint8_t volume; /* 0..100 of the output in use */
    bool muted;
    uint8_t source, sink; /* app_route_t in use */
    uint8_t level;        /* live input 0..100 */
    uint8_t wave[APP_WAVE];
    bool recording, playing, monitoring, tuning;
    uint32_t rec_ms, play_ms, play_total_ms;
    char playing_name[APP_PATH_MAX]; /* recording basename or full drive-relative path */
    uint16_t tune_hz10; /* 0: no pitch */
    int8_t tune_cents;
    uint8_t tune_note, tune_octave;
    uint8_t synth_wave; /* app_wave_t */
    /* drive */
    uint8_t drive; /* app_drive_state_t */
    char drive_label[24];
    uint32_t drive_total_mb, drive_free_mb;
    uint8_t copy; /* app_copy_t */
    uint16_t copy_done, copy_total;
    uint16_t drive_gen;
} app_snapshot_t;

/* ---- input events from USB devices --------------------------------------------- */
typedef enum { PI_KEY = 1, PI_MOUSE, PI_PAD, PI_MEDIA, PI_MIDI, PI_DIAL } app_input_kind_t;

/* Normalised gamepad buttons. */
enum {
    PAD_A = 1u << 0,
    PAD_B = 1u << 1,
    PAD_X = 1u << 2,
    PAD_Y = 1u << 3,
    PAD_L1 = 1u << 4,
    PAD_R1 = 1u << 5,
    PAD_L2 = 1u << 6,
    PAD_R2 = 1u << 7,
    PAD_SELECT = 1u << 8,
    PAD_START = 1u << 9,
    PAD_L3 = 1u << 10,
    PAD_R3 = 1u << 11,
    PAD_HOME = 1u << 12,
    PAD_UP = 1u << 13,
    PAD_DOWN = 1u << 14,
    PAD_LEFT = 1u << 15,
    PAD_RIGHT = 1u << 16,
};

/* Keyboard modifier bits (HID order). */
enum { KM_LCTRL = 1, KM_LSHIFT = 2, KM_LALT = 4, KM_LGUI = 8, KM_RCTRL = 16, KM_RSHIFT = 32, KM_RALT = 64, KM_RGUI = 128 };

/* HID usages the UI acts on. */
enum {
    KU_ENTER = 0x28, KU_ESC = 0x29, KU_BACKSPACE = 0x2A, KU_TAB = 0x2B, KU_SPACE = 0x2C,
    KU_CAPS = 0x39, KU_DELETE = 0x4C, KU_HOME = 0x4A, KU_PGUP = 0x4B, KU_END = 0x4D, KU_PGDN = 0x4E,
    KU_RIGHT = 0x4F, KU_LEFT = 0x50, KU_DOWN = 0x51, KU_UP = 0x52,
};

/* Consumer-page usages (media keys, dial). */
enum { MU_PLAY = 0xCD, MU_MUTE = 0xE2, MU_VOL_UP = 0xE9, MU_VOL_DOWN = 0xEA };

typedef struct {
    uint8_t kind; /* app_input_kind_t */
    uint8_t dev;  /* USB address */
    union {
        struct {
            uint8_t usage, mods;
            bool down;
            uint32_t cp; /* the character it types (US layout), 0 none */
        } key;
        struct {
            int16_t dx, dy;
            int8_t wheel, pan;
            uint8_t buttons; /* bit0 left, bit1 right, bit2 middle */
        } mouse;
        struct {
            uint32_t buttons; /* PAD_* */
            int8_t lx, ly, rx, ry; /* -127..127, y down positive */
            uint8_t lt, rt;
            uint8_t raw_count;  /* buttons the device has */
            uint32_t raw;       /* device button bits as numbered by it */
        } pad;
        struct {
            uint16_t usage;
            bool down;
        } media;
        struct {
            uint8_t status, d1, d2;
        } midi;
        struct {
            int8_t delta;
            bool down, press_changed;
        } dial;
    };
} app_input_t;

#ifdef __cplusplus
}
#endif
