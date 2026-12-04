/* B1 only. Inject one short-press latch into a successful AXP2101 status read. The
 * real I2C transaction, W1C acknowledgement, board worker, UI FIFO and panel all run. */
#include <stdio.h>
#include <string.h>
#include "board.h"
#include "board_display.h"
#include "cJSON.h"
#include "driver/i2c_master.h"
#include "esp_http_client.h"
#include "lwip/sockets.h"
#include "network.h"

static atomic_bool force_saver, request_short, parked;
static atomic_uint forced_reads, delivered, pauses, resumes;
static _Atomic(i2c_master_dev_handle_t) pmic_seen;
static bool phone_skipped;

power_save_mode_t __real_dash_power_save_mode(void);
esp_err_t __real_esp_lv_adapter_pause(int32_t timeout_ms);
esp_err_t __real_esp_lv_adapter_resume(void);
esp_err_t __real_i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn,
                                             uint8_t *r, size_t rn, int timeout);

power_save_mode_t __wrap_dash_power_save_mode(void)
{
    power_save_mode_t saved = __real_dash_power_save_mode();
    if (!atomic_load(&force_saver)) return saved;
    atomic_fetch_add(&forced_reads, 1);
    return POWER_SAVE_ON;
}

esp_err_t __wrap_i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn,
                                             uint8_t *r, size_t rn, int timeout)
{
    esp_err_t err = __real_i2c_master_transmit_receive(dev, w, wn, r, rn, timeout);
    if (err == ESP_OK && wn == 1 && rn == 1) {
        if (*w == 0x03 && *r == 0x4a) atomic_store(&pmic_seen, dev); /* Board's PMIC identification read. */
        if (*w == 0x49 && dev == atomic_load(&pmic_seen) && atomic_exchange(&request_short, false)) {
            *r |= 1u << 3;
            atomic_fetch_add(&delivered, 1);
        }
    }
    return err;
}

esp_err_t __wrap_esp_lv_adapter_pause(int32_t timeout_ms)
{
    esp_err_t err = __real_esp_lv_adapter_pause(timeout_ms);
    if (err == ESP_OK && !atomic_exchange(&parked, true)) atomic_fetch_add(&pauses, 1);
    return err;
}

esp_err_t __wrap_esp_lv_adapter_resume(void)
{
    esp_err_t err = __real_esp_lv_adapter_resume();
    if (err == ESP_OK && atomic_exchange(&parked, false)) atomic_fetch_add(&resumes, 1);
    return err;
}

#if CONFIG_LWIP_NETIF_LOOPBACK && !CONFIG_LWIP_IPV4_NAPT
/* Keep just the reply shape and the ephemeral local authentication token. No network
 * names, credentials, portfolio rows, balances, or tokens are written to the log. */
typedef struct { char *bytes; size_t used, cap; bool overflow; } reply_t;
static esp_err_t dark_body(esp_http_client_event_t *ev)
{
    if (ev->event_id != HTTP_EVENT_ON_DATA || ev->data_len <= 0) return ESP_OK;
    reply_t *r = ev->user_data;
    size_t size = (size_t)ev->data_len;
    if (size >= r->cap - r->used) r->overflow = true;
    else if (!r->overflow) {
        memcpy(r->bytes + r->used, ev->data, size);
        r->used += size;
        r->bytes[r->used] = 0;
    }
    return ESP_OK;
}

static cJSON *dark_json(esp_http_client_handle_t client, reply_t *reply)
{
    network_wipe(reply->bytes, reply->used + 1);
    reply->used = 0;
    reply->overflow = false;
    if (esp_http_client_perform(client) != ESP_OK || esp_http_client_get_status_code(client) != 200 ||
        !esp_http_client_is_complete_data_received(client) || reply->overflow) return NULL;
    return cJSON_ParseWithLengthOpts(reply->bytes, reply->used + 1, NULL, true);
}

static esp_netif_t *phone_netif(esp_netif_ip_info_t *ip)
{
    const char *keys[] = {"WIFI_STA_DEF", "WIFI_AP_DEF"};
    for (unsigned i = 0; i < 2; ++i) {
        esp_netif_t *net = esp_netif_get_handle_from_ifkey(keys[i]);
        if (net && esp_netif_is_netif_up(net) && esp_netif_get_ip_info(net, ip) == ESP_OK && ip->ip.addr) return net;
    }
    return NULL;
}

static bool dark_phone(void)
{
    esp_netif_ip_info_t ip;
    esp_netif_t *net = phone_netif(&ip);
    if (!net) {
        phone_skipped = true;
        ESP_LOGW(TAG, "DARK_HTTP SKIP no active STA or AP address");
        return true;
    }
    struct ifreq iface = {0};
    if (esp_netif_get_netif_impl_name(net, iface.ifr_name) != ESP_OK) return false;
    char host[16], body[24];
    snprintf(host, sizeof(host), IPSTR, IP2STR(&ip.ip));
    reply_t reply = {.cap = 512 + DASH_POS_MAX * 128}; /* Same upper bound as the summary serializer. */
    reply.bytes = heap_caps_calloc(1, reply.cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!reply.bytes) return false;
    esp_http_client_config_t cfg = {.host = host, .path = "/api/pair", .port = 80, .method = HTTP_METHOD_POST,
        .transport_type = HTTP_TRANSPORT_OVER_TCP, .addr_type = HTTP_ADDR_TYPE_INET, .if_name = &iface,
        .disable_auto_redirect = true, .max_authorization_retries = -1, .timeout_ms = 1500,
        .buffer_size = 512, .buffer_size_tx = 512, .event_handler = dark_body, .user_data = &reply};
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    network_status_t status;
    __real_dash_network_status(&status);
    snprintf(body, sizeof(body), "{\"code\":\"%.4s\"}", status.pairing_code);
    network_wipe(&status, sizeof(status));
    bool ok = client && esp_http_client_set_header(client, "Content-Type", "application/json") == ESP_OK &&
              esp_http_client_set_post_field(client, body, (int)strlen(body)) == ESP_OK;
    cJSON *json = ok ? dark_json(client, &reply) : NULL;
    char *token = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "token"));
    ok = token && strlen(token) == 32 && esp_http_client_set_header(client, "X-Dashboard-Token", token) == ESP_OK;
    if (token) network_wipe(token, strlen(token));
    cJSON_Delete(json);
    network_wipe(body, sizeof(body));
    if (ok) ok = esp_http_client_set_post_field(client, NULL, 0) == ESP_OK &&
                 esp_http_client_set_url(client, "/api/portfolio/summary") == ESP_OK &&
                 esp_http_client_set_method(client, HTTP_METHOD_GET) == ESP_OK;
    json = ok ? dark_json(client, &reply) : NULL;
    ok = cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(json, "revision")) &&
         cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(json, "summary")) &&
         cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(json, "positions"));
    cJSON_Delete(json);
    if (client) {
        char *header = NULL;
        esp_http_client_get_header(client, "X-Dashboard-Token", &header);
        if (header) network_wipe(header, strlen(header));
        esp_http_client_cleanup(client);
    }
    network_wipe(reply.bytes, reply.cap);
    heap_caps_free(reply.bytes);
    ESP_LOGI(TAG, "DARK_HTTP cached_portfolio_summary=%s", ok ? "PASS" : "FAIL");
    return ok;
}
#else
static bool dark_phone(void)
{
    phone_skipped = true;
    ESP_LOGW(TAG, "DARK_HTTP SKIP local netif loopback unavailable");
    return true;
}
#endif

static bool off_on(unsigned cycle)
{
    unsigned epoch = board_screen_epoch(), before = atomic_load(&delivered);
    if (!(epoch & 1) || atomic_load(&view) != PAGE_PORTFOLIO || !arm(PAGE_PORTFOLIO)) return false;
    /* Arm before OFF. The rapid second press must be able to arrive while the UI
     * still owns the mutex and is deciding whether to park. Only record the lit epoch. */
    awake_sample_epoch = epoch + 2;
    esp_lv_adapter_unlock();
    unsigned start = now_us();
    atomic_store(&request_short, true);
    /* Request the second press as soon as the epoch turns dark on the final cycle. */
    bool rapid = cycle == 2;
    while ((board_screen_epoch() == epoch || (!rapid && !atomic_load(&parked))) &&
           now_us() - start < TIMEOUT_MS * 1000u) vTaskDelay(1);
    if (board_screen_epoch() != epoch + 1 || atomic_load(&delivered) != before + 1 ||
        (!rapid && !atomic_load(&parked))) return false;
    unsigned off_us = now_us() - start, delta_tick = 0, dark_flushes = 0;
    bool quiet = true;
    if (!rapid) {
        vTaskDelay(pdMS_TO_TICKS(50)); /* Let the last already-queued color transaction finish. */
        unsigned tick = lv_tick_get(), colors = atomic_load(&completions);
        if (cycle == 0) quiet = dark_phone();
        vTaskDelay(pdMS_TO_TICKS(450));
        delta_tick = lv_tick_get() - tick;
        dark_flushes = atomic_load(&completions) - colors;
        quiet = quiet && !delta_tick && !dark_flushes && atomic_load(&parked) && board_screen_epoch() == epoch + 1;
    }
    start = now_us();
    atomic_store(&request_short, true);
    sample_t sample = {0};
    bool ok = finish(start, &sample);
    unsigned tick = lv_tick_get();
    vTaskDelay(pdMS_TO_TICKS(60));
    ok = ok && quiet && board_screen_epoch() == epoch + 2 && atomic_load(&view) == PAGE_PORTFOLIO &&
         atomic_load(&delivered) == before + 2 && !atomic_load(&parked) && lv_tick_get() != tick && sample.full;
    ESP_LOGI(TAG, "PWR cycle=%u rapid=%d off_us=%u stopped_tick_delta=%u dark_flushes=%u wake_complete_us=%u result=%s",
             cycle + 1, rapid, off_us, delta_tick, dark_flushes, sample.last, ok ? "PASS" : "FAIL");
    return ok;
}

static bool power_checks(void)
{
    board_power_t power;
    if (!dash_board_power(&power) || !power.usb || !atomic_load(&pmic_seen)) {
        ESP_LOGE(TAG, "PWR FAIL USB supply or verified AXP2101 unavailable");
        return false;
    }
    sample_t s;
    if (!switch_page(PAGE_WATCH, INPUT_NEXT, &s) || !switch_page(PAGE_PORTFOLIO, INPUT_NEXT, &s)) return false;
    uint32_t cfg_start, pf_start, cfg_end, pf_end;
    dash_store_revisions(&cfg_start, &pf_start);
    power_save_mode_t saved = __real_dash_power_save_mode();
    unsigned prior_pauses = atomic_load(&pauses), prior_resumes = atomic_load(&resumes);
    atomic_store(&force_saver, true);
    unsigned start = now_us();
    while (!atomic_load(&forced_reads) && now_us() - start < 4000000u) vTaskDelay(pdMS_TO_TICKS(10));
    bool ok = atomic_load(&forced_reads) != 0;
    for (unsigned i = 0; ok && i < 3; ++i) ok = off_on(i);
    atomic_store(&request_short, false);
    atomic_store(&force_saver, false);
    if (!(board_screen_epoch() & 1) && esp_lv_adapter_lock(500) == ESP_OK) {
        if (!(board_screen_epoch() & 1)) dash_ui_input(INPUT_POWER, EDGE_TOP);
        esp_lv_adapter_unlock();
    }
    unsigned p = atomic_load(&pauses) - prior_pauses, r = atomic_load(&resumes) - prior_resumes;
    dash_store_revisions(&cfg_end, &pf_end);
    bool unchanged = cfg_start == cfg_end && pf_start == pf_end && saved == __real_dash_power_save_mode();
    ok = ok && p >= 2 && p == r && unchanged;
    ESP_LOGI(TAG, "SAVER usb=1 forced_reads=%u pauses=%u resumes=%u revisions_unchanged=%d result=%s",
             atomic_load(&forced_reads), p, r, unchanged, ok ? "PASS" : "FAIL");
    return ok;
}
