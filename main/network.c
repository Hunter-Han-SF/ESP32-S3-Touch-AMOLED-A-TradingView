#include "network.h"
#include "board.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"

#if !CONFIG_MDNS_PREDEF_NETIF_STA || CONFIG_MDNS_PREDEF_NETIF_AP || CONFIG_MDNS_PREDEF_NETIF_ETH
#error "Enable only CONFIG_MDNS_PREDEF_NETIF_STA in the mDNS predefined interfaces"
#endif

/* Only the worker changes radio mode, station configuration or stored credentials. */
typedef struct { char ssid[33], password[65]; } credentials_t;
static credentials_t saved, pending;
static bool have_pending, pending_handoff, want_setup, want_scan, starting, ready;
static int64_t handoff_until;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static network_status_t display;
static portal_network_t public = {.result = "idle", .link = "offline", .scan_state = "idle"};
static esp_netif_t *sta_netif, *ap_netif;
static char sta_hostname[sizeof("a-board-001122334455")];
static char sta_fqdn[sizeof("a-board-001122334455.local")];
static const char *lan_host = "";
static bool mdns_started;
static EventGroupHandle_t events;
#define GOT_IP BIT0
#define DISCONNECTED BIT1
#define STA_STOPPED BIT2
#define STA_STARTED BIT3
#define TEMPORARY_DISCONNECT BIT4
#define ANY_DISCONNECT (DISCONNECTED | TEMPORARY_DISCONNECT)
#define CONNECT_TIMEOUT_MS 25000
#define CANDIDATE_RETRY_MS 1200
#define HANDOFF_WINDOW_MS 1200

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

const char *network_lan_host(void)
{
    portENTER_CRITICAL(&lock);
    const char *host = lan_host;
    portEXIT_CRITICAL(&lock);
    return host;
}

static void configure_sta_hostname(void)
{
    if (!sta_hostname[0]) {
        uint8_t mac[6];
        esp_err_t err = esp_wifi_get_mac(WIFI_IF_STA, mac);
        if (err != ESP_OK) {
            ESP_LOGW("network", "Could not read STA MAC (%s)", esp_err_to_name(err));
            return;
        }
        snprintf(sta_hostname, sizeof(sta_hostname), "a-board-%02x%02x%02x%02x%02x%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        snprintf(sta_fqdn, sizeof(sta_fqdn), "%s.local", sta_hostname);
    }
    const char *current = NULL;
    if (esp_netif_get_hostname(sta_netif, &current) == ESP_OK && current && !strcmp(current, sta_hostname)) return;
    esp_err_t err = esp_netif_set_hostname(sta_netif, sta_hostname);
    if (err != ESP_OK) ESP_LOGW("network", "Could not set DHCP hostname (%s)", esp_err_to_name(err));
}

static void mdns_name_changed(const char *hostname, void *arg)
{
    /* Espressif can rename on a LAN conflict. Hand out the canonical name only while we own it. */
    const char *host = hostname && !strcmp(hostname, sta_hostname) ? sta_fqdn : "";
    portENTER_CRITICAL(&lock);
    lan_host = host;
    portEXIT_CRITICAL(&lock);
}

static void stop_mdns(void)
{
    if (!mdns_started) return;
    mdns_free();
    mdns_started = false;
    mdns_name_changed(NULL, NULL);
}

static void start_mdns(void)
{
    if (!sta_hostname[0] || (mdns_started && network_lan_host()[0])) return;
    esp_err_t err = ESP_OK;
    if (!mdns_started) {
        err = mdns_init();
        mdns_started = err == ESP_OK;
        if (mdns_started) err = mdns_register_hostname_changed_callback(mdns_name_changed, NULL);
    }
    /* A new association can be on a different LAN from a previous name conflict. */
    if (err == ESP_OK) err = mdns_hostname_set(sta_hostname);
    if (err != ESP_OK) {
        stop_mdns();
        ESP_LOGW("network", "mDNS unavailable (%s)", esp_err_to_name(err));
    }
}

static void disable_sta_mdns(void)
{
    if (!mdns_started) return;
    /* The component handles STA_DISCONNECTED automatically. Our deliberate STA stop
     * or lease loss can also tear down lwIP multicast membership without that event. */
    esp_err_t err = mdns_netif_action(sta_netif, MDNS_EVENT_DISABLE_IP4 | MDNS_EVENT_DISABLE_IP6);
    if (err != ESP_OK) ESP_LOGW("network", "Could not disable STA mDNS (%s)", esp_err_to_name(err));
}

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
    out->wifi_configured = display.wifi_configured;
    portEXIT_CRITICAL(&lock);
}

void dash_network_setup(void)
{
    portENTER_CRITICAL(&lock);
    if (!display.setup_ap) want_setup = true;
    portEXIT_CRITICAL(&lock);
}

static bool valid_credentials(const char *ssid, const char *password)
{
    if (!ssid || !password) return false;
    size_t n = strnlen(ssid, 33), p = strnlen(password, 65);
    if (!n || n > 32 || p > 64 || (p && p < 8)) return false;
    for (size_t i = 0; i < p; ++i) {
        if (p == 64 && !isxdigit((unsigned char)password[i])) return false;
    }
    return true;
}

esp_err_t network_prepare_wifi(const char *ssid, const char *password)
{
    if (!valid_credentials(ssid, password)) return ESP_ERR_INVALID_ARG;
    esp_err_t err = ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&lock);
    if (ready && display.setup_ap && !public.scanning && !pending.ssid[0] &&
        strcmp(public.result, "testing") && strcmp(public.result, "saved")) {
        strlcpy(pending.ssid, ssid, sizeof(pending.ssid));
        strlcpy(pending.password, password, sizeof(pending.password));
        err = ESP_OK;
    }
    portEXIT_CRITICAL(&lock);
    return err;
}

static void finish_wifi_request(bool response_sent, bool handoff)
{
    portENTER_CRITICAL(&lock);
    if (response_sent && pending.ssid[0]) {
        have_pending = true;
        pending_handoff = handoff;
        public.result = "testing";
    } else {
        network_wipe(&pending, sizeof(pending));
    }
    portEXIT_CRITICAL(&lock);
}

void network_finish_wifi_request(bool response_sent) { finish_wifi_request(response_sent, false); }
void network_finish_handoff_request(bool response_sent) { finish_wifi_request(response_sent, true); }

void network_handoff_ack(void)
{
    portENTER_CRITICAL(&lock);
    handoff_until = 0;
    portEXIT_CRITICAL(&lock);
}

esp_err_t network_request_scan(void)
{
    esp_err_t err = ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&lock);
    if (ready && !public.scanning && !pending.ssid[0] && strcmp(public.link, "connecting") &&
        strcmp(public.result, "testing") && !(display.setup_ap && !strcmp(public.result, "saved"))) {
        want_scan = public.scanning = true;
        public.scan_state = "scanning";
        public.count = 0;
        memset(public.networks, 0, sizeof(public.networks));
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
    network_wipe(&saved, sizeof(saved));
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

static bool temporary_disconnect(unsigned reason)
{
    return reason == WIFI_REASON_AUTH_EXPIRE || reason == WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY ||
           reason == WIFI_REASON_ASSOC_TOOMANY || reason == WIFI_REASON_ASSOC_COMEBACK_TIME_TOO_LONG ||
           reason == WIFI_REASON_BEACON_TIMEOUT;
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (((ip_event_got_ip_t *)data)->esp_netif == sta_netif) {
            xEventGroupClearBits(events, ANY_DISCONNECT);
            xEventGroupSetBits(events, GOT_IP);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        xEventGroupClearBits(events, GOT_IP | TEMPORARY_DISCONNECT);
        xEventGroupSetBits(events, DISCONNECTED);
    } else if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *event = data;
            unsigned reason = event ? event->reason : 0;
            ESP_LOGW("network", "STA disconnected (reason %u)", reason);
            xEventGroupClearBits(events, GOT_IP | ANY_DISCONNECT);
            xEventGroupSetBits(events, temporary_disconnect(reason) ? TEMPORARY_DISCONNECT : DISCONNECTED);
        } else if (id == WIFI_EVENT_STA_STOP) {
            xEventGroupClearBits(events, GOT_IP);
            xEventGroupSetBits(events, STA_STOPPED);
        } else if (id == WIFI_EVENT_STA_START) {
            xEventGroupSetBits(events, STA_STARTED);
        }
    }
}

static void update_address_locked(void)
{
    strlcpy(display.address, display.setup_ap ? public.ap_ip : public.sta_ip, sizeof(display.address));
}

static void set_link(const char *state, const esp_ip4_addr_t *ip, int64_t receipt_until)
{
    char addr[16] = "";
    if (ip) snprintf(addr, sizeof(addr), IPSTR, IP2STR(ip));
    portENTER_CRITICAL(&lock);
    public.link = state;
    display.online = ip != NULL;
    strlcpy(public.sta_ip, addr, sizeof(public.sta_ip));
    if (receipt_until) {
        handoff_until = receipt_until;
        public.result = "saved";
    }
    if (!ip) handoff_until = 0;
    update_address_locked();
    portEXIT_CRITICAL(&lock);
}

static esp_err_t set_ap(bool enabled)
{
    bool changed = display.setup_ap != enabled;
    if (changed) {
        esp_err_t err = esp_wifi_set_mode(enabled ? WIFI_MODE_APSTA : WIFI_MODE_STA);
        if (err != ESP_OK) return err;
    } else if (!enabled || public.ap_ip[0]) return ESP_OK;
    char addr[16] = "";
    if (enabled) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(ap_netif, &info) == ESP_OK && info.ip.addr)
            snprintf(addr, sizeof(addr), IPSTR, IP2STR(&info.ip));
    }
    portENTER_CRITICAL(&lock);
    display.setup_ap = enabled;
    /* Only a verified, committed candidate closes the setup AP. */
    if (changed) {
        public.result = enabled ? "idle" : "saved";
        handoff_until = 0;
    }
    strlcpy(public.ap_ip, addr, sizeof(public.ap_ip));
    update_address_locked();
    portEXIT_CRITICAL(&lock);
    return ESP_OK;
}

/* Reserve the radio under the same lock as HTTP scan admission, including a saved-STA retry. */
static bool reserve_connection(void)
{
    portENTER_CRITICAL(&lock);
    bool available = !public.scanning && !pending.ssid[0];
    if (available) public.link = "connecting";
    portEXIT_CRITICAL(&lock);
    return available;
}

static esp_err_t connect_wifi(const credentials_t *c)
{
    configure_sta_hostname();
    start_mdns();
    wifi_config_t wifi = {0};
    memcpy(wifi.sta.ssid, c->ssid, strlen(c->ssid));
    memcpy(wifi.sta.password, c->password, strlen(c->password));
    wifi.sta.threshold.authmode = *c->password ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wifi);
    network_wipe(&wifi, sizeof(wifi));
    xEventGroupClearBits(events, GOT_IP | ANY_DISCONNECT);
    return err == ESP_OK ? esp_wifi_connect() : err;
}

/* A real STA stop/start is a barrier between candidates (including two passwords for the
 * same SSID). It resets DHCP and drains the previous station events without stopping AP. */
static esp_err_t reset_station(void)
{
    disable_sta_mdns();
    xEventGroupClearBits(events, STA_STOPPED);
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK && !(xEventGroupWaitBits(events, STA_STOPPED, pdTRUE, pdFALSE,
                                                pdMS_TO_TICKS(3000)) & STA_STOPPED))
        err = ESP_ERR_TIMEOUT;
    xEventGroupClearBits(events, STA_STARTED);
    esp_err_t restore = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) return err;
    if (restore != ESP_OK) return restore;
    return (xEventGroupWaitBits(events, STA_STARTED, pdTRUE, pdFALSE, pdMS_TO_TICKS(3000)) & STA_STARTED)
           ? ESP_OK : ESP_ERR_TIMEOUT;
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

/* The SDK bounds a blocking scan and returns its own timeout. Only this worker waits.
 * Each call owns the driver list until it is drained, including empty and failed scans. */
static void scan_networks(void)
{
    char names[NETWORK_SCAN_MAX][33] = {0};
    unsigned count = 0;
    uint16_t found = 0;
    esp_err_t err = esp_wifi_scan_start(NULL, true);
    if (err == ESP_ERR_WIFI_TIMEOUT) esp_wifi_scan_stop();
    if (err == ESP_OK) err = esp_wifi_scan_get_ap_num(&found);
    for (unsigned i = 0; err == ESP_OK && i < found && count < NETWORK_SCAN_MAX; ++i) {
        wifi_ap_record_t record;
        err = esp_wifi_scan_get_ap_record(&record);
        if (err != ESP_OK) break;
        record.ssid[sizeof(record.ssid) - 1] = 0;
        const char *ssid = (const char *)record.ssid;
        if (!*ssid) continue;
        unsigned j = 0;
        while (j < count && strcmp(ssid, names[j])) ++j;
        if (j == count) strlcpy(names[count++], ssid, sizeof(names[0]));
    }
    esp_err_t cleanup = esp_wifi_clear_ap_list();
    if (err == ESP_OK) err = cleanup;
    portENTER_CRITICAL(&lock);
    if (err == ESP_OK) {
        public.count = count;
        memcpy(public.networks, names, count * sizeof(names[0]));
    }
    public.scan_state = err == ESP_OK ? "ready" : "error";
    public.scanning = false;
    portEXIT_CRITICAL(&lock);
}

static void wifi_worker(void *arg)
{
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    credentials_t candidate = {0};
    bool testing = false, candidate_handoff = false, candidate_retried = false;
    bool connecting = false, online = false;
    bool setup_active = !saved.ssid[0];
    unsigned failures = 0;
    int64_t retry = 0, deadline = 0;
    for (;;) {
        portENTER_CRITICAL(&lock);
        bool setup = want_setup, submitted = have_pending, scan = want_scan;
        want_setup = have_pending = want_scan = false;
        if (submitted) {
            candidate = pending;
            candidate_handoff = pending_handoff;
            network_wipe(&pending, sizeof(pending));
        }
        portEXIT_CRITICAL(&lock);
        if (setup) setup_active = true;
        if (setup_active) set_ap(true);
        if (scan) scan_networks();

        int64_t now = now_ms();
        EventBits_t bits = xEventGroupGetBits(events);
        bool failed = false;
        if (submitted) {
            testing = true;
            candidate_retried = false;
            deadline = now + CONNECT_TIMEOUT_MS;
            online = connecting = false;
            set_link("connecting", NULL, 0);
            failed = !display.setup_ap || reset_station() != ESP_OK;
            retry = 0;
            bits = 0;
        }
        const credentials_t *target = testing ? &candidate : &saved;
        if ((testing || connecting) && now >= deadline) failed = true;
        if (!failed && !online && !connecting && target->ssid[0] && now >= retry && reserve_connection()) {
            failed = connect_wifi(target) != ESP_OK;
            connecting = !failed;
            if (!testing) deadline = now + CONNECT_TIMEOUT_MS;
            bits = 0;
        }
        if ((online || connecting) && (bits & ANY_DISCONNECT)) {
            if (testing && !candidate_retried && (bits & TEMPORARY_DISCONNECT) && now + CANDIDATE_RETRY_MS < deadline) {
                /* Some routers refuse immediate reassociation after a deliberate STA stop. */
                candidate_retried = true;
                connecting = false;
                retry = now + CANDIDATE_RETRY_MS;
                ESP_LOGW("network", "Retrying candidate once in %u ms", (unsigned)CANDIDATE_RETRY_MS);
            } else failed = true;
        }
        if (!failed && (connecting || online) && (bits & GOT_IP)) {
            esp_ip4_addr_t ip;
            if (station_ip(target, &ip)) {
                xEventGroupClearBits(events, GOT_IP);
                int64_t receipt_until = 0;
                if (testing) {
                    esp_err_t err = save_wifi(&candidate);
                    if (err == ESP_OK && candidate_handoff) receipt_until = now_ms() + HANDOFF_WINDOW_MS;
                    network_wipe(&candidate, sizeof(candidate));
                    testing = false;
                    failed = err != ESP_OK;
                    portENTER_CRITICAL(&lock);
                    if (failed) public.result = "storage";
                    else display.wifi_configured = true;
                    portEXIT_CRITICAL(&lock);
                    if (!failed) setup_active = false;
                }
                if (!failed) {
                    online = true;
                    connecting = false;
                    failures = 0;
                    set_link("online", &ip, receipt_until);
                    esp_netif_sntp_start();
                }
            }
        }
        if (failed) {
            disable_sta_mdns();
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
            if (failures < 6) ++failures;
            retry = now + (1000LL << (failures - 1));
            set_link(saved.ssid[0] ? "retry" : "offline", NULL, 0);
        }
        int delay_ms = 200;
        if (!setup_active && display.setup_ap) {
            portENTER_CRITICAL(&lock);
            int64_t until = handoff_until;
            portEXIT_CRITICAL(&lock);
            int64_t remaining = until - now_ms();
            if (remaining <= 0) set_ap(false);
            else if (remaining < delay_ms) delay_ms = (int)remaining;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

static void sync_rtc(struct timeval *tv) { dash_board_time_synced(); }

static esp_err_t configure_radio(void)
{
    esp_err_t err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) return err;
    wifi_config_t ap = {0};
    char *ssid = (char *)ap.ap.ssid;
    strcpy(ssid, "A-Board-");
    network_random_string(ssid + strlen(ssid), 6);
    char code[sizeof(display.pairing_code)];
    uint16_t sample;
    do { esp_fill_random(&sample, sizeof(sample)); } while (sample >= 60000); /* six full sets of 0000–9999 */
    snprintf(code, sizeof(code), "%04u", (unsigned)(sample % 10000));
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ap.ap.max_connection = 3;
    ap.ap.channel = 1;
    /* Install the SSID before the first beacon, even on a later explicit setup request. */
    err = esp_wifi_stop();
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err == ESP_OK) {
        portENTER_CRITICAL(&lock);
        strlcpy(display.ap_ssid, ssid, sizeof(display.ap_ssid));
        memcpy(display.pairing_code, code, sizeof(code));
        portEXIT_CRITICAL(&lock);
    }
    network_wipe(code, sizeof(code));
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
    portENTER_CRITICAL(&lock);
    display.wifi_configured = saved.ssid[0] != '\0';
    portEXIT_CRITICAL(&lock);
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
    configure_sta_hostname();
    /* Install the STA responder before our worker can see GOT_IP or close the setup AP.
     * The component tracks association loss, new leases and reconnects on WIFI_STA_DEF. */
    start_mdns();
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
    if (!saved.ssid[0]) {
        err = set_ap(true);
        if (err != ESP_OK) goto fail;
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
    stop_mdns();
    if (radio) { esp_wifi_stop(); esp_wifi_deinit(); }
    if (sta_netif) esp_netif_destroy_default_wifi(sta_netif);
    if (ap_netif) esp_netif_destroy_default_wifi(ap_netif);
    if (events) vEventGroupDelete(events);
    sta_netif = ap_netif = NULL;
    events = NULL;
    portENTER_CRITICAL(&lock);
    starting = false;
    network_wipe(&display, sizeof(display));
    display.wifi_configured = saved.ssid[0] != '\0';
    public.ap_ip[0] = '\0';
    portEXIT_CRITICAL(&lock);
    return err;
}
