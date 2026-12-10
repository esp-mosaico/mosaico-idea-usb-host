// SPDX-License-Identifier: Apache-2.0
#include "app_net.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#if CONFIG_ESP_IRIS_TRANSPORT_TCP
#include "esp_iris.h"
#include "esp_mac.h"
#include "mdns.h"
#endif
#include "mosaico_shared.h"
#include "nvs.h"

static const char *TAG = "app_net";

#define RETRY_MS 3000
/* Board-side joins: a new network gets this long, retried every TRY_MS, before
 * the station goes back to the saved one. */
#define JOIN_MS 20000
#define TRY_MS 1000
#define SCAN_TRIES 5
#define NVS_NS "usb_host"

static struct {
    esp_netif_t *sta;
    esp_timer_handle_t retry, work, deadline;
    _Atomic bool wifi_up, connected, associated;
#if CONFIG_ESP_IRIS_TRANSPORT_TCP
    bool mdns_up;
#endif
    bool sntp_up;
    char ssid[33]; /* the network the station is set to (a join's while it runs) */
    char ip[16];
    /* Wi-Fi page, under wlock. Requests are run by work_cb (esp_timer task). */
    SemaphoreHandle_t wlock;
    bool want_scan, want_join, want_forget, want_cancel;
    uint32_t request_epoch, active_epoch;
    char req_ssid[33], req_pass[APP_PASS_MAX + 1];
    bool trying, joined_now;
    uint8_t fail_now, last_reason;
    int64_t try_until_us;
    char try_pass[APP_PASS_MAX + 1];
    uint8_t join, join_fail, join_gen;
    char join_ssid[33];
    bool scanning, scan_aborted;
    int scan_tries;
    uint8_t scan_gen;
    int n_aps;
    app_ap_t aps[APP_APS];
} s;

static void kick(uint32_t delay_ms)
{
    esp_timer_stop(s.work);
    esp_timer_start_once(s.work, (uint64_t)delay_ms * 1000);
}

/* A scan owns the radio until it ends; SCAN_DONE resumes the retries. */
static void retry_cb(void *arg)
{
    (void)arg;
    bool connect = false;
    if (s.wlock) {
        xSemaphoreTake(s.wlock, portMAX_DELAY);
        connect = !s.scanning && s.ssid[0] != 0;
        xSemaphoreGive(s.wlock);
    }
    if (connect) {
        esp_wifi_connect();
    }
}

static void retry_in(uint32_t ms)
{
    esp_timer_stop(s.retry);
    esp_timer_start_once(s.retry, (uint64_t)ms * 1000);
}

static void start_mdns(void)
{
#if CONFIG_ESP_IRIS_TRANSPORT_TCP
    if (s.mdns_up) {
        return;
    }
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_BASE);
    char host[24];
    snprintf(host, sizeof(host), "usb-host-%02x%02x", mac[4], mac[5]);
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS unavailable");
        return;
    }
    if (mdns_hostname_set(host) != ESP_OK) {
        mdns_free();
        ESP_LOGW(TAG, "mDNS hostname unavailable");
        return;
    }
    esp_err_t err = esp_iris_mdns_register(NULL);
    if (err != ESP_OK) {
        mdns_free();
        ESP_LOGW(TAG, "Iris mDNS registration failed (%s)", esp_err_to_name(err));
        return;
    }
    s.mdns_up = true;
    ESP_LOGI(TAG, "mDNS %s.local advertises ESP-Iris", host);
#endif
}

/* USB Host has no time-zone setting: it shows China Standard Time (TZ configured at start). */
static void start_sntp(void)
{
    if (s.sntp_up) {
        return;
    }
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
#if CONFIG_LWIP_SNTP_MAX_SERVERS >= 2
    cfg.num_of_servers = 2;
    cfg.servers[1] = "pool.ntp.org";
#endif
    if (esp_netif_sntp_init(&cfg) == ESP_OK) {
        s.sntp_up = true;
    }
}

static bool same_ssid(const uint8_t *ssid, uint8_t len, const char *want)
{
    return len == strnlen(want, 32) && memcmp(ssid, want, len) == 0;
}

static uint8_t fail_kind(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return PJF_PASSWORD;
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return PJF_NOT_FOUND;
    default:
        return PJF_OTHER;
    }
}

static int ap_cmp(const void *a, const void *b)
{
    return ((const app_ap_t *)b)->rssi - ((const app_ap_t *)a)->rssi;
}

/* Event task. One entry per name (its strongest access point); hidden
 * networks are left out. Records live on the heap: the event stack is small. */
static void __attribute__((noinline)) scan_done(bool aborted)
{
    if (aborted) {
        esp_wifi_clear_ap_list();
        xSemaphoreTake(s.wlock, portMAX_DELAY);
        s.scanning = false;
        s.scan_aborted = false;
        s.scan_tries = 0;
        xSemaphoreGive(s.wlock);
        kick(0);
        return;
    }
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    n = n > 64 ? 64 : n;
    wifi_ap_record_t *rec = n ? heap_caps_calloc(n, sizeof(*rec), MALLOC_CAP_SPIRAM) : NULL;
    if (!rec || esp_wifi_scan_get_ap_records(&n, rec) != ESP_OK) {
        n = 0;
        esp_wifi_clear_ap_list();
    }
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    s.n_aps = 0;
    for (int i = 0; i < n; i++) {
        const char *name = (const char *)rec[i].ssid;
        if (!name[0]) {
            continue;
        }
        int j = 0;
        while (j < s.n_aps && strcmp(s.aps[j].ssid, name) != 0) {
            j++;
        }
        if (j == s.n_aps && s.n_aps < APP_APS) {
            s.n_aps++;
        } else if (j == s.n_aps) {
            j = 0;
            for (int k = 1; k < s.n_aps; k++) {
                j = s.aps[k].rssi < s.aps[j].rssi ? k : j;
            }
            if (rec[i].rssi <= s.aps[j].rssi) {
                continue;
            }
        } else if (rec[i].rssi <= s.aps[j].rssi) {
            continue;
        }
        snprintf(s.aps[j].ssid, sizeof(s.aps[j].ssid), "%s", name);
        s.aps[j].rssi = rec[i].rssi;
        s.aps[j].open = rec[i].authmode == WIFI_AUTH_OPEN;
    }
    qsort(s.aps, (size_t)s.n_aps, sizeof(s.aps[0]), ap_cmp);
    s.scanning = false;
    s.scan_aborted = false;
    s.scan_tries = 0;
    s.scan_gen++;
    int found = s.n_aps;
    bool need_retry = !s.trying && !atomic_load(&s.associated) && s.ssid[0] != 0;
    xSemaphoreGive(s.wlock);
    free(rec);
    ESP_LOGI(TAG, "scan: %d networks", found);
    if (need_retry) {
        retry_in(200);
    }
    kick(0);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        xSemaphoreTake(s.wlock, portMAX_DELAY);
        bool has_ssid = s.ssid[0] != 0;
        xSemaphoreGive(s.wlock);
        if (has_ssid) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        xSemaphoreTake(s.wlock, portMAX_DELAY);
        bool scanning = s.scanning;
        bool aborted = s.scan_aborted;
        xSemaphoreGive(s.wlock);
        if (scanning) {
            scan_done(aborted);
        } else {
            esp_wifi_clear_ap_list();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        const wifi_event_sta_connected_t *ev = data;
        atomic_store(&s.associated, true);
        xSemaphoreTake(s.wlock, portMAX_DELAY);
        bool joined = s.trying && s.active_epoch == s.request_epoch && same_ssid(ev->ssid, ev->ssid_len, s.ssid);
        s.joined_now |= joined;
        xSemaphoreGive(s.wlock);
        if (joined) {
            kick(0);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *ev = data;
        atomic_store(&s.associated, false);
        uint32_t wait_ms = RETRY_MS;
        xSemaphoreTake(s.wlock, portMAX_DELAY);
        atomic_store(&s.connected, false);
        s.ip[0] = 0;
        if (s.trying && s.active_epoch == s.request_epoch && same_ssid(ev->ssid, ev->ssid_len, s.ssid)) {
            if (ev->reason != WIFI_REASON_ASSOC_LEAVE) {
                s.last_reason = ev->reason;
                if (fail_kind(ev->reason) == PJF_PASSWORD) {
                    s.fail_now = PJF_PASSWORD;
                }
            }
            wait_ms = TRY_MS;
        }
        bool failed = s.fail_now != PJF_NONE, target = s.ssid[0] != 0;
        xSemaphoreGive(s.wlock);
        if (failed) {
            kick(0);
        } else if (target) {
            retry_in(wait_ms);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        char ssid_copy[33], ip_copy[16];
        xSemaphoreTake(s.wlock, portMAX_DELAY);
        snprintf(s.ip, sizeof(s.ip), IPSTR, IP2STR(&ev->ip_info.ip));
        atomic_store(&s.connected, true);
        snprintf(ssid_copy, sizeof(ssid_copy), "%s", s.ssid);
        snprintf(ip_copy, sizeof(ip_copy), "%s", s.ip);
        xSemaphoreGive(s.wlock);
        ESP_LOGI(TAG, "Wi-Fi %s, IP %s", ssid_copy, ip_copy);
        start_mdns();
        start_sntp();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        xSemaphoreTake(s.wlock, portMAX_DELAY);
        atomic_store(&s.connected, false);
        s.ip[0] = 0;
        xSemaphoreGive(s.wlock);
    }
}

static bool nvs_pair(const char *ns, char *ssid, char *pass, bool *present)
{
    nvs_handle_t h;
    *present = false;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t n = 33, m = APP_PASS_MAX + 1;
    esp_err_t err = nvs_get_str(h, "wifi_ssid", ssid, &n);
    bool ok = err == ESP_OK && ssid[0];
    if (ok) {
        esp_err_t pw_err = nvs_get_str(h, "wifi_pass", pass, &m);
        if (pw_err == ESP_ERR_NVS_NOT_FOUND) {
            pass[0] = 0;
        } else if (pw_err != ESP_OK) {
            ssid[0] = pass[0] = 0;
            ok = false;
        }
    }
    nvs_close(h);
    *present = err == ESP_OK;
    return ok;
}

/* App's own choice (NVS "usb_host") wins; a forgotten choice is kept as an empty
 * name so nothing is joined. Otherwise Vibe Mode's saved credentials are read
 * read-only from sysmeta/shared. Returns 0 none, 1 USB Host, 2 Vibe. */
static int load_saved(char *ssid, char *pass)
{
    ssid[0] = pass[0] = 0;
    bool present;
    if (nvs_pair(NVS_NS, ssid, pass, &present)) {
        return 1;
    }
    if (present) {
        return 0;
    }
    ssid[0] = pass[0] = 0;
    if (mosaico_shared_get("wifi_ssid", ssid, 33) != ESP_OK || !ssid[0]) {
        ssid[0] = 0;
        return 0;
    }
    esp_err_t pw_err = mosaico_shared_get("wifi_password", pass, APP_PASS_MAX + 1);
    if (pw_err == ESP_ERR_NVS_NOT_FOUND) {
        pass[0] = 0;
    } else if (pw_err != ESP_OK) {
        /* Per vibe-settings contract, oversized/unreadable passwords are NOT open networks. */
        ESP_LOGW(TAG, "ignoring Vibe Mode Wi-Fi credentials (password read: %s)", esp_err_to_name(pw_err));
        ssid[0] = pass[0] = 0;
        return 0;
    }
    return 2;
}

static void save_network(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "wifi_ssid", ssid);
        if (err == ESP_OK) {
            err = pass ? nvs_set_str(h, "wifi_pass", pass) : nvs_erase_key(h, "wifi_pass");
            err = err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
        }
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "saving the Wi-Fi choice failed (%s)", esp_err_to_name(err));
    }
}

static esp_err_t apply_config(const char *ssid, const char *pass)
{
    wifi_config_t wc = {0};
    memcpy(wc.sta.ssid, ssid, strnlen(ssid, sizeof(wc.sta.ssid)));
    memcpy(wc.sta.password, pass, strnlen(pass, sizeof(wc.sta.password)));
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    memset(&wc, 0, sizeof(wc));
    return err;
}

static void set_target(const char *ssid)
{
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    snprintf(s.ssid, sizeof(s.ssid), "%s", ssid);
    xSemaphoreGive(s.wlock);
}

static void rejoin_saved(void)
{
    char ssid[33], pass[APP_PASS_MAX + 1];
    bool saved = load_saved(ssid, pass) != 0;
    set_target(ssid);
    if (saved) {
        if (apply_config(ssid, pass) != ESP_OK || esp_wifi_connect() != ESP_OK) {
            retry_in(RETRY_MS);
        }
    }
    memset(pass, 0, sizeof(pass));
}

static void join_now(const char *ssid, const char *pass, uint32_t epoch)
{
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    if (epoch != s.request_epoch || s.join != PJ_TRYING) {
        xSemaphoreGive(s.wlock);
        return;
    }
    bool scanning = s.scanning;
    if (scanning) {
        s.scan_aborted = true;
    }
    xSemaphoreGive(s.wlock);
    esp_timer_stop(s.retry);
    if (scanning) {
        esp_wifi_scan_stop();
    }
    ESP_LOGI(TAG, "joining %s from the board", ssid);
    /* Disconnect before arming s.trying so a queued STA_DISCONNECTED from a
     * previous attempt on the same SSID cannot kill the new join. */
    esp_wifi_disconnect();
    esp_err_t err = apply_config(ssid, pass);
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    if (epoch != s.request_epoch || s.join != PJ_TRYING) {
        xSemaphoreGive(s.wlock);
        return;
    }
    s.active_epoch = epoch;
    s.trying = true;
    s.joined_now = false;
    s.fail_now = PJF_NONE;
    s.last_reason = 0;
    s.try_until_us = esp_timer_get_time() + JOIN_MS * 1000LL;
    snprintf(s.ssid, sizeof(s.ssid), "%s", ssid);
    snprintf(s.try_pass, sizeof(s.try_pass), "%s", pass);
    xSemaphoreGive(s.wlock);
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    if (err != ESP_OK) {
        retry_in(TRY_MS);
    }
    esp_timer_stop(s.deadline);
    esp_timer_start_once(s.deadline, JOIN_MS * 1000ULL);
}

static void joined(uint32_t epoch)
{
    char ssid[33], pass[APP_PASS_MAX + 1];
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    if (!s.trying || epoch != s.active_epoch || epoch != s.request_epoch) {
        xSemaphoreGive(s.wlock);
        return;
    }
    snprintf(ssid, sizeof(ssid), "%s", s.ssid);
    memcpy(pass, s.try_pass, sizeof(pass));
    memset(s.try_pass, 0, sizeof(s.try_pass));
    s.trying = false;
    s.join = PJ_JOINED;
    xSemaphoreGive(s.wlock);
    esp_timer_stop(s.deadline);
    save_network(ssid, pass);
    memset(pass, 0, sizeof(pass));
    ESP_LOGI(TAG, "joined %s; saved on USB Host", ssid);
}

static void join_failed(uint8_t why, uint32_t epoch)
{
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    if (!s.trying || epoch != s.active_epoch || epoch != s.request_epoch) {
        xSemaphoreGive(s.wlock);
        return;
    }
    ESP_LOGW(TAG, "joining %s failed (%u, last reason %u)", s.ssid, why, (unsigned)s.last_reason);
    memset(s.try_pass, 0, sizeof(s.try_pass));
    s.trying = false;
    s.join = PJ_FAILED;
    s.join_fail = why;
    xSemaphoreGive(s.wlock);
    esp_timer_stop(s.deadline);
    esp_timer_stop(s.retry);
    esp_wifi_disconnect();
    rejoin_saved();
}

static void forget_now(uint32_t epoch)
{
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    if (epoch != s.request_epoch) {
        xSemaphoreGive(s.wlock);
        return;
    }
    memset(s.try_pass, 0, sizeof(s.try_pass));
    s.trying = false;
    s.ssid[0] = 0;
    s.join = PJ_IDLE;
    xSemaphoreGive(s.wlock);
    save_network("", NULL);
    esp_timer_stop(s.deadline);
    esp_timer_stop(s.retry);
    esp_wifi_disconnect();
    ESP_LOGI(TAG, "forgot the network; offline until one is picked");
}

static void cancel_now(uint32_t epoch)
{
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    if (epoch != s.request_epoch) {
        xSemaphoreGive(s.wlock);
        return;
    }
    s.trying = s.joined_now = false;
    s.join = PJ_IDLE;
    s.join_fail = s.fail_now = PJF_NONE;
    memset(s.try_pass, 0, sizeof(s.try_pass));
    xSemaphoreGive(s.wlock);
    esp_timer_stop(s.deadline);
    esp_timer_stop(s.retry);
    esp_wifi_disconnect();
    rejoin_saved();
}

static void scan_now(void)
{
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    bool busy = s.scanning;
    s.scanning = true;
    s.want_scan = false;
    xSemaphoreGive(s.wlock);
    if (busy) {
        return;
    }
    esp_timer_stop(s.retry);
    const wifi_scan_config_t sc = {.show_hidden = false};
    esp_err_t err = esp_wifi_scan_start(&sc, false);
    if (err == ESP_ERR_WIFI_STATE && !atomic_load(&s.associated)) {
        esp_wifi_disconnect();
        err = esp_wifi_scan_start(&sc, false);
    }
    if (err == ESP_OK) {
        return;
    }
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    s.scanning = false;
    bool again = ++s.scan_tries < SCAN_TRIES;
    if (again) {
        s.want_scan = true;
    } else {
        s.scan_tries = 0;
        s.scan_gen++;
    }
    bool need_retry = !again && !atomic_load(&s.associated) && s.ssid[0] != 0;
    xSemaphoreGive(s.wlock);
    if (again) {
        kick(300);
    } else if (need_retry) {
        retry_in(200);
    }
}

static void work_cb(void *arg)
{
    (void)arg;
    char ssid[33], pass[APP_PASS_MAX + 1];
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    bool forget = s.want_forget, join = s.want_join, ok = s.joined_now, cancel = s.want_cancel;
    uint32_t epoch = s.request_epoch, active_epoch = s.active_epoch;
    uint8_t fail = s.fail_now;
    if (s.trying && !ok && !fail && esp_timer_get_time() >= s.try_until_us) {
        fail = fail_kind(s.last_reason);
    }
    s.want_forget = s.want_join = s.joined_now = s.want_cancel = false;
    s.fail_now = PJF_NONE;
    memcpy(ssid, s.req_ssid, sizeof(ssid));
    memcpy(pass, s.req_pass, sizeof(pass));
    memset(s.req_pass, 0, sizeof(s.req_pass));
    xSemaphoreGive(s.wlock);
    if (forget) {
        forget_now(epoch);
    } else if (cancel) {
        cancel_now(epoch);
    } else if (join) {
        join_now(ssid, pass, epoch);
    } else if (ok) {
        joined(active_epoch);
    } else if (fail) {
        join_failed(fail, active_epoch);
    }
    memset(pass, 0, sizeof(pass));
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    bool scan = s.want_scan && !s.trying;
    xSemaphoreGive(s.wlock);
    if (scan) {
        scan_now();
    }
}

static void deadline_cb(void *arg)
{
    (void)arg;
    kick(0);
}

void app_net_scan(void)
{
    if (!atomic_load(&s.wifi_up)) {
        return;
    }
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    s.want_scan = true;
    s.scan_tries = 0;
    xSemaphoreGive(s.wlock);
    kick(0);
}

int app_net_list(app_ap_t *out, int max)
{
    if (!s.wlock || !out || max <= 0) {
        return 0;
    }
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    int n = s.n_aps < max ? s.n_aps : max;
    memcpy(out, s.aps, (size_t)n * sizeof(*out));
    xSemaphoreGive(s.wlock);
    return n;
}

void app_net_join(const char *ssid, const char *password)
{
    if (!atomic_load(&s.wifi_up) || !ssid || !password || !ssid[0] || strlen(ssid) > 32 || strlen(password) > APP_PASS_MAX) {
        return;
    }
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    snprintf(s.req_ssid, sizeof(s.req_ssid), "%s", ssid);
    snprintf(s.req_pass, sizeof(s.req_pass), "%s", password);
    s.request_epoch++;
    s.trying = s.joined_now = false;
    s.fail_now = PJF_NONE;
    memset(s.try_pass, 0, sizeof(s.try_pass));
    s.want_join = true;
    s.want_forget = s.want_cancel = false;
    s.join = PJ_TRYING;
    s.join_fail = PJF_NONE;
    s.join_gen++;
    snprintf(s.join_ssid, sizeof(s.join_ssid), "%s", ssid);
    xSemaphoreGive(s.wlock);
    kick(0);
}

void app_net_forget(void)
{
    if (!atomic_load(&s.wifi_up)) {
        return;
    }
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    s.want_forget = true;
    s.request_epoch++;
    s.trying = s.joined_now = false;
    s.join = PJ_IDLE;
    s.join_fail = s.fail_now = PJF_NONE;
    s.join_gen++;
    memset(s.try_pass, 0, sizeof(s.try_pass));
    s.want_join = s.want_cancel = false;
    memset(s.req_pass, 0, sizeof(s.req_pass));
    xSemaphoreGive(s.wlock);
    kick(0);
}

void app_net_cancel(void)
{
    if (!atomic_load(&s.wifi_up) || !s.wlock) {
        return;
    }
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    if (!s.trying && !s.want_join && s.join != PJ_TRYING) {
        xSemaphoreGive(s.wlock);
        return;
    }
    s.want_cancel = true;
    s.request_epoch++;
    s.trying = false;
    memset(s.try_pass, 0, sizeof(s.try_pass));
    s.want_join = s.joined_now = false;
    s.join = PJ_IDLE;
    s.join_gen++;
    s.fail_now = s.join_fail = PJF_NONE;
    memset(s.req_pass, 0, sizeof(s.req_pass));
    xSemaphoreGive(s.wlock);
    kick(0);
}

esp_err_t app_net_start(void)
{
    /* Set TZ once during single-threaded boot before the render task calls localtime_r(). */
    setenv("TZ", "CST-8", 1);
    tzset();
    char ssid[33] = {0}, pass[APP_PASS_MAX + 1] = {0};
    bool wifi_inited = false, ev_wifi = false, ev_got = false, ev_lost = false;
    esp_err_t err = ESP_OK;

    s.wlock = xSemaphoreCreateMutex();
    if (!s.wlock) {
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t wargs = {.callback = work_cb, .name = "wifi_work"};
    const esp_timer_create_args_t dargs = {.callback = deadline_cb, .name = "wifi_join"};
    const esp_timer_create_args_t targs = {.callback = retry_cb, .name = "wifi_retry"};
    if ((err = esp_timer_create(&wargs, &s.work)) != ESP_OK ||
        (err = esp_timer_create(&dargs, &s.deadline)) != ESP_OK ||
        (err = esp_timer_create(&targs, &s.retry)) != ESP_OK) {
        goto fail;
    }

    int from = load_saved(ssid, pass);
    set_target(ssid);
    if ((err = esp_netif_init()) != ESP_OK) {
        goto fail;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        goto fail;
    }
    s.sta = esp_netif_create_default_wifi_sta();
    if (!s.sta) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if ((err = esp_wifi_init(&cfg)) != ESP_OK) {
        goto fail;
    }
    wifi_inited = true;
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if ((err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL)) != ESP_OK) {
        goto fail;
    }
    ev_wifi = true;
    if ((err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL)) != ESP_OK) {
        goto fail;
    }
    ev_got = true;
    if ((err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_event, NULL)) != ESP_OK) {
        goto fail;
    }
    ev_lost = true;
    if ((err = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK) {
        goto fail;
    }
#if CONFIG_ESP_IRIS_TRANSPORT_TCP
    /* Modem sleep delays every reply to the next beacon, so a TCP screenshot
     * can outlast the Gateway's request window. Keep normal builds power-saving. */
    if (esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK) {
        ESP_LOGW(TAG, "modem sleep stays on");
    }
#endif
    err = from ? apply_config(ssid, pass) : ESP_OK;
    memset(pass, 0, sizeof(pass));
    if (err != ESP_OK || (err = esp_wifi_start()) != ESP_OK) {
        goto fail;
    }
    atomic_store(&s.wifi_up, true);
    static const char *const from_name[] = {"", "on USB Host", "in Vibe Mode"};
    if (from) {
        ESP_LOGI(TAG, "joining %s (saved %s)", ssid, from_name[from]);
    } else {
        ESP_LOGW(TAG, "no Wi-Fi saved; pick one in SETTINGS > Wi-Fi");
    }
    return ESP_OK;

fail:
    memset(pass, 0, sizeof(pass));
    if (ev_lost) esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_LOST_IP, on_event);
    if (ev_got) esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event);
    if (ev_wifi) esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event);
    if (wifi_inited) esp_wifi_deinit();
    if (s.sta) { esp_netif_destroy_default_wifi(s.sta); s.sta = NULL; }
    if (s.retry) { esp_timer_delete(s.retry); s.retry = NULL; }
    if (s.deadline) { esp_timer_delete(s.deadline); s.deadline = NULL; }
    if (s.work) { esp_timer_delete(s.work); s.work = NULL; }
    if (s.wlock) { vSemaphoreDelete(s.wlock); s.wlock = NULL; }
    return err;
}

void app_net_clock(char *out, int cap)
{
    if (!out || cap <= 0) {
        return;
    }
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    if (t.tm_year + 1900 < 2025 || strftime(out, (size_t)cap, "%H:%M", &t) == 0) {
        snprintf(out, (size_t)cap, "%s", "");
    }
}

void app_net_snapshot(app_snapshot_t *out)
{
    if (!out) {
        return;
    }
    if (!s.wlock) {
        out->ssid[0] = '\0';
        out->ip[0] = '\0';
        out->wifi_connected = false;
        return;
    }
    xSemaphoreTake(s.wlock, portMAX_DELAY);
    const bool conn = atomic_load(&s.connected);
    snprintf(out->ssid, sizeof(out->ssid), "%s", s.ssid);
    snprintf(out->ip, sizeof(out->ip), "%s", conn ? s.ip : "");
    out->wifi_connected = conn;
    out->wifi_scanning = s.scanning || s.want_scan;
    out->scan_gen = s.scan_gen;
    out->join_gen = s.join_gen;
    out->join = s.join;
    out->join_fail = s.join_fail;
    snprintf(out->join_ssid, sizeof(out->join_ssid), "%s", s.join_ssid);
    xSemaphoreGive(s.wlock);
}
