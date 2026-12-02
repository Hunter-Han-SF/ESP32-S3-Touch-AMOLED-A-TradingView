#include "network.h"
#include "board.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_event.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"

/* Only the worker changes radio mode, station configuration or stored credentials. */
typedef struct { char ssid[33], password[65]; } credentials_t;
static credentials_t saved, pending;
static bool have_pending, want_setup, want_scan, starting, ready;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static network_status_t display;
static portal_network_t public = {.result = "idle", .link = "offline"};
static esp_netif_t *sta_netif, *ap_netif;
static EventGroupHandle_t events;
#define GOT_IP BIT0
#define DISCONNECTED BIT1
#define STA_STOPPED BIT2
#define SCAN_DONE BIT3

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

void network_wipe(void *buffer, size_t size)
{
    volatile unsigned char *p = buffer;
    while (size--) *p++ = 0;
}

/* Radio is running whenever this is called, enabling the hardware entropy source. */
void network_random_string(char *out, size_t length)
{
    static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    esp_fill_random(out, length);
    for (size_t i = 0; i < length; ++i) out[i] = alphabet[(unsigned char)out[i] & 31];
    out[length] = 0;
}

void dash_network_status(network_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&lock);
    *out = display;
    portEXIT_CRITICAL(&lock);
}

void network_public_status(portal_network_t *out)
{
    portENTER_CRITICAL(&lock);
    *out = public;
    portEXIT_CRITICAL(&lock);
}

void dash_network_setup(void)
{
    portENTER_CRITICAL(&lock);
    want_setup = true;
    portEXIT_CRITICAL(&lock);
}

static bool valid_credentials(const char *ssid, const char *password)
{
    size_t n = strnlen(ssid, 33), p = strnlen(password, 65);
    if (!n || n > 32 || p > 64 || (p && p < 8)) return false;
    for (size_t i = 0; i < p; ++i) {
        if (p == 64 && !isxdigit((unsigned char)password[i])) return false;
    }
    return true;
}

esp_err_t network_try_wifi(const char *ssid, const char *password)
{
    if (!valid_credentials(ssid, password)) return ESP_ERR_INVALID_ARG;
    esp_err_t err = ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&lock);
    if (ready && display.setup_ap && strcmp(public.result, "testing") != 0) {
        strlcpy(pending.ssid, ssid, sizeof(pending.ssid));
        strlcpy(pending.password, password, sizeof(pending.password));
        have_pending = true;
        public.result = "testing";
        err = ESP_OK;
    }
    portEXIT_CRITICAL(&lock);
    return err;
}

esp_err_t network_request_scan(void)
{
    esp_err_t err = ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&lock);
    if (ready && !public.scanning && strcmp(public.result, "testing") != 0) {
        want_scan = public.scanning = true;
        err = ESP_OK;
    }
    portEXIT_CRITICAL(&lock);
    return err;
}

static esp_err_t save_wifi(const credentials_t *creds)
{
    if (!strcmp(creds->ssid, saved.ssid) && !strcmp(creds->password, saved.password)) return ESP_OK;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("dash_wifi", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(nvs, "station_v1", creds, sizeof(*creds));
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err == ESP_OK) saved = *creds;
    return err;
}

static esp_err_t load_wifi(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("dash_wifi", NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    size_t len = sizeof(saved);
    err = nvs_get_blob(nvs, "station_v1", &saved, &len);
    nvs_close(nvs);
    if (err != ESP_OK || len != sizeof(saved) || !valid_credentials(saved.ssid, saved.password)) {
        network_wipe(&saved, sizeof(saved));
    }
    return (err == ESP_ERR_NVS_NOT_FOUND || err == ESP_ERR_NVS_INVALID_LENGTH ||
            err == ESP_ERR_NVS_TYPE_MISMATCH) ? ESP_OK : err;
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (((ip_event_got_ip_t *)data)->esp_netif == sta_netif) {
            xEventGroupClearBits(events, DISCONNECTED);
            xEventGroupSetBits(events, GOT_IP);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        xEventGroupClearBits(events, GOT_IP);
        xEventGroupSetBits(events, DISCONNECTED);
    } else if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_DISCONNECTED || id == WIFI_EVENT_STA_STOP) {
            xEventGroupClearBits(events, GOT_IP);
            xEventGroupSetBits(events, id == WIFI_EVENT_STA_STOP ? STA_STOPPED : DISCONNECTED);
        } else if (id == WIFI_EVENT_SCAN_DONE) {
            xEventGroupSetBits(events, SCAN_DONE);
        }
    }
}

static bool hold_ap;   /* worker-owned: user is configuring Wi-Fi on the hotspot */

static void update_address_locked(void)
{
    const char *address = display.setup_ap && (hold_ap || !display.online) ? public.ap_ip : public.sta_ip;
    strlcpy(display.address, address, sizeof(display.address));
}

static void set_link(const char *state, const esp_ip4_addr_t *ip)
{
    char addr[16] = "";
    if (ip) snprintf(addr, sizeof(addr), IPSTR, IP2STR(ip));
    portENTER_CRITICAL(&lock);
    public.link = state;
    display.online = ip != NULL;
    strlcpy(public.sta_ip, addr, sizeof(public.sta_ip));
    update_address_locked();
    portEXIT_CRITICAL(&lock);
}

static esp_err_t set_ap(bool enabled)
{
    if (display.setup_ap == enabled) return ESP_OK;    /* preserve associated phone sessions */
    esp_err_t err = esp_wifi_set_mode(enabled ? WIFI_MODE_APSTA : WIFI_MODE_STA);
    if (err != ESP_OK) return err;
    char addr[16] = "";
    if (enabled) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(ap_netif, &info) == ESP_OK)
            snprintf(addr, sizeof(addr), IPSTR, IP2STR(&info.ip));
    }
    portENTER_CRITICAL(&lock);
    display.setup_ap = enabled;
    strlcpy(public.ap_ip, addr, sizeof(public.ap_ip));
    update_address_locked();
    portEXIT_CRITICAL(&lock);
    return ESP_OK;
}

static esp_err_t connect_wifi(const credentials_t *c)
{
    wifi_config_t wifi = {0};
    memcpy(wifi.sta.ssid, c->ssid, strlen(c->ssid));
    memcpy(wifi.sta.password, c->password, strlen(c->password));
    wifi.sta.threshold.authmode = *c->password ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wifi);
    network_wipe(&wifi, sizeof(wifi));
    xEventGroupClearBits(events, GOT_IP | DISCONNECTED);
    return err == ESP_OK ? esp_wifi_connect() : err;
}

/* A real STA stop/start is a barrier between candidates (including two passwords for the
 * same SSID). It resets DHCP and drains the previous station events without stopping AP. */
static esp_err_t reset_station(void)
{
    xEventGroupClearBits(events, STA_STOPPED);
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK && !(xEventGroupWaitBits(events, STA_STOPPED, pdTRUE, pdFALSE,
                                                pdMS_TO_TICKS(3000)) & STA_STOPPED))
        err = ESP_ERR_TIMEOUT;
    esp_err_t restore = esp_wifi_set_mode(WIFI_MODE_APSTA);
    return err == ESP_OK ? restore : err;
}

static bool station_ip(const credentials_t *creds, esp_ip4_addr_t *ip)
{
    wifi_ap_record_t ap;
    esp_netif_ip_info_t info;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK || strcmp((const char *)ap.ssid, creds->ssid) ||
        esp_netif_get_ip_info(sta_netif, &info) != ESP_OK || !info.ip.addr) return false;
    *ip = info.ip;
    return true;
}

static void finish_scan(bool collect)
{
    char names[NETWORK_SCAN_MAX][33] = {0};
    unsigned count = 0;
    uint16_t n = NETWORK_SCAN_MAX;
    wifi_ap_record_t *records = collect ? calloc(n, sizeof(*records)) : NULL;
    if (records && esp_wifi_scan_get_ap_records(&n, records) == ESP_OK) {
        for (unsigned i = 0; i < n; ++i) {
            const char *s = (const char *)records[i].ssid;
            if (!*s) continue;
            unsigned j = 0;
            while (j < count && strcmp(s, names[j])) ++j;
            if (j == count) strlcpy(names[count++], s, sizeof(names[0]));
        }
    } else {
        esp_wifi_clear_ap_list();
    }
    free(records);
    portENTER_CRITICAL(&lock);
    public.count = count;
    memcpy(public.networks, names, sizeof(names));
    public.scanning = false;
    portEXIT_CRITICAL(&lock);
}

static void wifi_worker(void *arg)
{
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    credentials_t candidate = {0};
    bool testing = false, connecting = false, online = false;
    unsigned failures = 0;
    int64_t retry = 0, deadline = 0, close_ap = 0, scan_deadline = 0;
    for (;;) {
        int64_t now = now_ms();
        portENTER_CRITICAL(&lock);
        bool setup = want_setup, submitted = have_pending, scan = want_scan;
        want_setup = have_pending = want_scan = false;
        if (submitted) { candidate = pending; network_wipe(&pending, sizeof(pending)); }
        portEXIT_CRITICAL(&lock);
        if (setup || submitted) {
            hold_ap = true;
            close_ap = 0;
            portENTER_CRITICAL(&lock);
            update_address_locked();
            portEXIT_CRITICAL(&lock);
        }
        if (hold_ap || !saved.ssid[0] || failures >= 3) set_ap(true);

        EventBits_t bits = xEventGroupGetBits(events);
        if (scan_deadline && (submitted || (bits & SCAN_DONE) || now >= scan_deadline)) {
            if (!(bits & SCAN_DONE)) esp_wifi_scan_stop();
            finish_scan(!submitted && (bits & SCAN_DONE));
            scan_deadline = 0;
        }
        if (scan) {
            xEventGroupClearBits(events, SCAN_DONE);
            if (!submitted && !testing && !connecting && esp_wifi_scan_start(NULL, false) == ESP_OK)
                scan_deadline = now + 8000;
            else finish_scan(false);
        }
        bool failed = false;
        if (submitted) {
            testing = true;
            online = connecting = false;
            set_link("connecting", NULL);
            failed = !display.setup_ap || reset_station() != ESP_OK;
            retry = 0;
            bits = 0;
        }
        const credentials_t *target = testing ? &candidate : &saved;
        if (!failed && !online && !connecting && !scan_deadline && target->ssid[0] && now >= retry) {
            set_link("connecting", NULL);
            failed = connect_wifi(target) != ESP_OK;
            connecting = !failed;
            deadline = now + 25000;
            bits = 0;
        }
        if ((online || connecting) && (bits & DISCONNECTED)) failed = true;
        if (connecting && now >= deadline) failed = true;
        if (!failed && (connecting || online) && (bits & GOT_IP)) {
            esp_ip4_addr_t ip;
            if (station_ip(target, &ip)) {
                xEventGroupClearBits(events, GOT_IP);
                if (testing) {
                    esp_err_t err = save_wifi(&candidate);
                    network_wipe(&candidate, sizeof(candidate));
                    testing = false;
                    portENTER_CRITICAL(&lock);
                    public.result = err == ESP_OK ? "saved" : "storage";
                    portEXIT_CRITICAL(&lock);
                    if (err != ESP_OK) failed = true;
                    else hold_ap = false;
                }
                if (!failed) {
                    online = true;
                    connecting = false;
                    failures = 0;
                    set_link("online", &ip);
                    esp_netif_sntp_start();
                    if (!hold_ap && display.setup_ap) close_ap = now + 90000;
                }
            }
        }
        if (failed) {
            esp_wifi_disconnect();
            if (testing) {
                portENTER_CRITICAL(&lock);
                public.result = "failed";
                portEXIT_CRITICAL(&lock);
                testing = false;
                network_wipe(&candidate, sizeof(candidate));
                failures = 0;
            }
            online = connecting = false;
            close_ap = 0;
            if (failures < 6) ++failures;
            retry = now + (1000LL << (failures - 1));
            set_link(saved.ssid[0] ? "retry" : "offline", NULL);
        }
        if (online && close_ap && now >= close_ap && set_ap(false) == ESP_OK) close_ap = 0;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

static void sync_rtc(struct timeval *tv) { dash_board_time_synced(); }

static esp_err_t configure_radio(void)
{
    esp_err_t err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) return err;
    network_status_t initial = {0};
    memcpy(initial.ap_ssid, "A-Board-", 8);
    network_random_string(initial.ap_ssid + 8, 6);
    network_random_string(initial.ap_password, 16);
    network_random_string(initial.pairing_code, 8);
    /* Configure WPA2 while the driver is stopped. Even the first AP beacon uses it. */
    err = esp_wifi_stop();
    wifi_config_t ap = {0};
    strcpy((char *)ap.ap.ssid, initial.ap_ssid);
    strcpy((char *)ap.ap.password, initial.ap_password);
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.max_connection = 3;
    ap.ap.channel = 1;
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err == ESP_OK) {
        portENTER_CRITICAL(&lock);
        display = initial;
        portEXIT_CRITICAL(&lock);
    }
    network_wipe(&ap, sizeof(ap));
    network_wipe(&initial, sizeof(initial));
    return err;
}

esp_err_t dash_network_start(void)
{
    portENTER_CRITICAL(&lock);
    bool running = ready, busy = starting;
    if (!running && !busy) starting = true;
    portEXIT_CRITICAL(&lock);
    if (running || busy) return running ? ESP_OK : ESP_ERR_INVALID_STATE;

    bool radio = false, clock = false;
    TaskHandle_t worker = NULL;
    esp_event_handler_instance_t wifi_handler = NULL, ip_handler = NULL;
    esp_err_t err = load_wifi();   /* dash_store_init has already initialized the NVS partition */
    if (err == ESP_OK) err = esp_netif_init();
    if (err == ESP_OK) {
        err = esp_event_loop_create_default();
        if (err == ESP_ERR_INVALID_STATE) err = ESP_OK;
    }
    if (err != ESP_OK) goto fail;
    sta_netif = esp_netif_create_default_wifi_sta();
    ap_netif = esp_netif_create_default_wifi_ap();
    events = xEventGroupCreate();
    if (!sta_netif || !ap_netif || !events) { err = ESP_ERR_NO_MEM; goto fail; }
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable = 0;
    err = esp_wifi_init(&init);
    if (err != ESP_OK) goto fail;
    radio = true;
    err = configure_radio();
    if (err != ESP_OK) goto fail;
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL, &wifi_handler);
    if (err == ESP_OK) err = esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                                                 wifi_event, NULL, &ip_handler);
    if (err != ESP_OK) goto fail;
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
    sntp.start = false;
    sntp.wait_for_sync = false;
    sntp.sync_cb = sync_rtc;
    err = esp_netif_sntp_init(&sntp);
    if (err != ESP_OK) goto fail;
    clock = true;
    if (xTaskCreate(wifi_worker, "dash_wifi", 4608, NULL, 4, &worker) != pdPASS) {
        err = ESP_ERR_NO_MEM; goto fail;
    }
    err = network_portal_start(sta_netif, ap_netif);
    if (err != ESP_OK) goto fail;
    portENTER_CRITICAL(&lock);
    ready = true;
    starting = false;
    portEXIT_CRITICAL(&lock);
    xTaskNotifyGive(worker);
    return ESP_OK;
fail:
    if (worker) vTaskDelete(worker);
    if (clock) esp_netif_sntp_deinit();
    if (wifi_handler) esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler);
    if (ip_handler) esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, ip_handler);
    if (radio) { esp_wifi_stop(); esp_wifi_deinit(); }
    if (sta_netif) esp_netif_destroy_default_wifi(sta_netif);
    if (ap_netif) esp_netif_destroy_default_wifi(ap_netif);
    if (events) vEventGroupDelete(events);
    sta_netif = ap_netif = NULL;
    events = NULL;
    portENTER_CRITICAL(&lock);
    starting = false;
    network_wipe(&display, sizeof(display));
    portEXIT_CRITICAL(&lock);
    return err;
}
