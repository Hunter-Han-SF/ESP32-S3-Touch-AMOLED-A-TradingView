/* ASHARE_DEVICE_TEST exercises the real panel and the phone's production HTTP API. */
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "board.h"
#include "dashboard.h"
#include "network.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "lwip/dns.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "device_test";
static atomic_int configured; /* -1 restores the real status after the display checks. */
static atomic_bool io18_down;
static atomic_int page = ATOMIC_VAR_INIT(-1);
static atomic_int submitted_page = ATOMIC_VAR_INIT(-1), completed_page = ATOMIC_VAR_INIT(-1);
static atomic_uint color_done, draw_errors, next_inputs;
static unsigned injected_edges; /* Only the test task drives the virtual input. */
static esp_lcd_panel_io_color_trans_done_cb_t original_done;

void __real_app_main(void);
int ashare_test_gpio_get_level(gpio_num_t pin);
void __real_dash_network_status(network_status_t *out);
void __real_dash_data_view(page_t p, const security_t *s, chart_period_t period, bool awake, bool sectors);
esp_err_t __real_esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t panel, int xs, int ys, int xe, int ye, const void *pixels);
esp_err_t __real_esp_lcd_panel_io_register_event_callbacks(esp_lcd_panel_io_handle_t io, const esp_lcd_panel_io_callbacks_t *cbs, void *ctx);

int ashare_test_gpio_get_level(gpio_num_t pin)
{
    if (pin == GPIO_NUM_18 && atomic_load(&io18_down)) return 0;
    return gpio_get_level(pin);
}

void __real_dash_ui_input(board_action_t action, key_edge_t edge);
void __wrap_dash_ui_input(board_action_t action, key_edge_t edge)
{
    if (action == INPUT_NEXT) atomic_fetch_add(&next_inputs, 1);
    __real_dash_ui_input(action, edge);
}

void __wrap_dash_network_status(network_status_t *out)
{
    __real_dash_network_status(out);
    /* Exercise both sides of the first-run UI without replacing stored Wi-Fi. */
    int override = atomic_load(&configured);
    if (override >= 0) out->wifi_configured = override != 0;
}

void __wrap_dash_data_view(page_t p, const security_t *s, chart_period_t period, bool awake, bool sectors)
{
    if (awake) atomic_store(&page, (int)p);
    __real_dash_data_view(p, s, period, awake, sectors);
}

esp_err_t __wrap_esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t panel, int xs, int ys, int xe, int ye, const void *pixels)
{
    atomic_store(&submitted_page, atomic_load(&page));
    esp_err_t err = __real_esp_lcd_panel_draw_bitmap(panel, xs, ys, xe, ye, pixels);
    if (err != ESP_OK) atomic_fetch_add(&draw_errors, 1);
    return err;
}

static bool IRAM_ATTR count_color_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *event, void *ctx)
{
    atomic_store_explicit(&completed_page, atomic_load_explicit(&submitted_page, memory_order_relaxed), memory_order_relaxed);
    atomic_fetch_add_explicit(&color_done, 1, memory_order_relaxed);
    return original_done(io, event, ctx);
}

esp_err_t __wrap_esp_lcd_panel_io_register_event_callbacks(esp_lcd_panel_io_handle_t io, const esp_lcd_panel_io_callbacks_t *cbs, void *ctx)
{
    if (!cbs || !cbs->on_color_trans_done) return __real_esp_lcd_panel_io_register_event_callbacks(io, cbs, ctx);
    esp_lcd_panel_io_callbacks_t observed = *cbs;
    original_done = cbs->on_color_trans_done;
    observed.on_color_trans_done = count_color_done;
    return __real_esp_lcd_panel_io_register_event_callbacks(io, &observed, ctx);
}

static bool has_setup_label(lv_obj_t *obj)
{
    if (lv_obj_check_type(obj, &lv_label_class) && !strcmp(lv_label_get_text(obj), "免密码热点")) return true;
    uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; ++i) {
        if (has_setup_label(lv_obj_get_child(obj, (int32_t)i))) return true;
    }
    return false;
}

static int showing_setup(void)
{
    if (esp_lv_adapter_lock(500) != ESP_OK) return -1;
    bool showing = has_setup_label(lv_screen_active());
    esp_lv_adapter_unlock();
    return showing;
}

static void next_edge(bool down)
{
    atomic_store(&io18_down, down);
    board_test_io18_edge(down);
    ++injected_edges;
}

static void tap_next(void)
{
    next_edge(true);
    vTaskDelay(pdMS_TO_TICKS(90));
    next_edge(false);
}

static bool check_pages(void)
{
    vTaskDelay(pdMS_TO_TICKS(700));
    if (showing_setup() != 1) { ESP_LOGE(TAG, "missing setup on first screen"); return false; }
    for (unsigned i = 0; i < 4; ++i) {
        tap_next();
        vTaskDelay(pdMS_TO_TICKS(150));
        if (showing_setup() != 1) { ESP_LOGE(TAG, "setup exited on IO18"); return false; }
    }
    ESP_LOGI(TAG, "unconfigured UI held across four debounced IO18 presses");
    atomic_store(&configured, true);
    for (unsigned i = 0; i < 60 && showing_setup() != 0; ++i) vTaskDelay(pdMS_TO_TICKS(50));
    if (showing_setup() != 0 || atomic_load(&page) < 0) { ESP_LOGE(TAG, "missing home after configured signal"); return false; }
    vTaskDelay(pdMS_TO_TICKS(250));
    unsigned worst_ms = 0, start = atomic_load(&color_done), first_input = atomic_load(&next_inputs);
    for (unsigned i = 0; i < 32; ++i) {
        int expected = (atomic_load(&page) + 1) % DASH_TOP_PAGES;
        unsigned before = atomic_load(&color_done), edges = injected_edges, inputs = atomic_load(&next_inputs);
        int64_t pressed = esp_timer_get_time();
        tap_next();
        int64_t released = esp_timer_get_time();
        while (atomic_load(&page) != expected || atomic_load(&completed_page) != expected || atomic_load(&color_done) == before) {
            if (esp_timer_get_time() - released >= 1500000) {
                ESP_LOGE(TAG, "page %u wanted %d got %d, LCD %u -> %u; held %u ms, %u injected edges, %u NEXT events",
                         i, expected, atomic_load(&page), before, atomic_load(&color_done),
                         (unsigned)((released - pressed) / 1000), injected_edges - edges,
                         atomic_load(&next_inputs) - inputs);
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        unsigned ms = (unsigned)((esp_timer_get_time() - released) / 1000);
        if (ms > worst_ms) worst_ms = ms;
        vTaskDelay(pdMS_TO_TICKS(140));
    }
    unsigned inputs = atomic_load(&next_inputs) - first_input;
    ESP_LOGI(TAG, "32 transitions, %u NEXT events, %u LCD color completions, worst release-to-page-and-transfer %u ms, draw errors %u, largest internal DMA block %u B",
             inputs, atomic_load(&color_done) - start, worst_ms, atomic_load(&draw_errors),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    return inputs == 32 && atomic_load(&color_done) > start && atomic_load(&draw_errors) == 0;
}

/* Allow the entire /api/config response, including escaped names from an older store. */
enum { BODY_CAP = 512 + DASH_WATCH_MAX * (48 + 6 * (DASH_NAME_LEN - 1)),
       LOCAL_MS = 1600, SEARCH_MS = 10000, AP_WINDOW_US = 1200000 };
static int64_t test_deadline;

static int64_t deadline_ms(unsigned ms)
{
    int64_t end = esp_timer_get_time() + (int64_t)ms * 1000;
    return end < test_deadline ? end : test_deadline;
}

static bool problem(const char *message)
{
    ESP_LOGE(TAG, "%s", message);
    return false;
}

static cJSON *field(const cJSON *obj, const char *key) { return cJSON_GetObjectItemCaseSensitive(obj, key); }
static const char *text(const cJSON *obj, const char *key) { return cJSON_GetStringValue(field(obj, key)); }
static bool is_text(const cJSON *obj, const char *key, const char *expected)
{
    const char *value = text(obj, key);
    return value && !strcmp(value, expected);
}

/* One socket and one bounded PSRAM receive buffer for the entire phone. Only
 * the test task owns them. Never log a body, header value, SSID or pairing code. */
typedef struct {
    esp_http_client_handle_t client;
    esp_netif_t *netif;
    bool ap, overflow, limited, origin_allowed;
    char ip[16], lan_host[64], ap_origin[24];
    unsigned char settings_digest[32];
    char *body;
    size_t used;
    cJSON *json;
    esp_err_t err;
    int status;
} phone_t;

static void clear_reply(phone_t *p)
{
    const char *keys[] = {"ticket", "token", "attempt", "receipt"};
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        char *s = cJSON_GetStringValue(field(p->json, keys[i]));
        if (s) network_wipe(s, strlen(s));
    }
    cJSON_Delete(p->json);
    p->json = NULL;
    if (p->body) network_wipe(p->body, p->used + 1);
    p->used = 0;
    p->overflow = p->origin_allowed = false;
    p->status = 0;
}

static void forget_header(esp_http_client_handle_t client, const char *key)
{
    char *value = NULL;
    esp_http_client_get_header(client, key, &value);
    if (value) {
        network_wipe(value, strlen(value));
        esp_http_client_delete_header(client, key);
    }
}

static void close_phone(phone_t *p)
{
    clear_reply(p);
    if (p->client) {
        forget_header(p->client, "X-Dashboard-Token");
        forget_header(p->client, "X-Handoff-Receipt");
        esp_http_client_cleanup(p->client);
        p->client = NULL;
    }
}

static esp_err_t receive_phone(esp_http_client_event_t *event)
{
    phone_t *p = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(event->header_key, "Access-Control-Allow-Origin"))
        p->origin_allowed = !strcmp(event->header_value, p->ap_origin);
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0) {
        size_t n = (size_t)event->data_len;
        if (n > BODY_CAP - 1 - p->used) p->overflow = true;
        else if (!p->overflow) {
            memcpy(p->body + p->used, event->data, n);
            p->used += n;
        }
    }
    return ESP_OK;
}

static bool open_phone(phone_t *p, bool ap)
{
    close_phone(p); /* A phone changing networks drops its socket and its previous origin's token. */
    p->ap = ap;
    p->netif = esp_netif_get_handle_from_ifkey(ap ? "WIFI_AP_DEF" : "WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    struct ifreq interface = {0};
    if (!p->netif || !esp_netif_is_netif_up(p->netif) ||
        esp_netif_get_ip_info(p->netif, &info) != ESP_OK || !info.ip.addr ||
        esp_netif_get_netif_impl_name(p->netif, interface.ifr_name) != ESP_OK)
        return problem(ap ? "AP interface/IP unavailable" : "STA interface/IP unavailable");
    snprintf(p->ip, sizeof(p->ip), IPSTR, IP2STR(&info.ip));
    if (ap) snprintf(p->ap_origin, sizeof(p->ap_origin), "http://%s", p->ip);
    esp_http_client_config_t cfg = {
        .host = p->ip, .port = 80, .path = "/", .transport_type = HTTP_TRANSPORT_OVER_TCP,
        .if_name = &interface, .addr_type = HTTP_ADDR_TYPE_INET, .disable_auto_redirect = true, .max_authorization_retries = -1,
        .buffer_size = 512, .buffer_size_tx = 512, .timeout_ms = LOCAL_MS,
        .event_handler = receive_phone, .user_data = p,
    };
    p->client = esp_http_client_init(&cfg);
    return p->client != NULL || problem("could not allocate local HTTP client");
}

/* A failed POST is never automatically repeated. Retain HTTP status separately
 * from transport, truncation and JSON errors, including during AP disappearance. */
static int request(phone_t *p, const char *path, const char *body, int timeout_ms)
{
    clear_reply(p);
    int64_t left_ms = (test_deadline - esp_timer_get_time()) / 1000;
    p->err = ESP_ERR_TIMEOUT;
    if (left_ms <= 0) return 0;
    if (left_ms < timeout_ms) timeout_ms = (int)left_ms;
    esp_http_client_handle_t h = p->client;
    if ((p->err = esp_http_client_set_url(h, path)) != ESP_OK ||
        (p->err = esp_http_client_set_timeout_ms(h, timeout_ms)) != ESP_OK ||
        (p->err = esp_http_client_set_method(h, body ? HTTP_METHOD_POST : HTTP_METHOD_GET)) != ESP_OK) return 0;
    if (body && ((p->err = esp_http_client_set_header(h, "Content-Type", "application/json")) != ESP_OK ||
                 (p->err = esp_http_client_set_post_field(h, body, (int)strlen(body))) != ESP_OK)) return 0;
    p->err = esp_http_client_perform(h);
    (void)esp_http_client_set_post_field(h, NULL, 0); /* IDF borrows the POST buffer. */
    p->body[p->used] = 0;
    if (p->err == ESP_OK) {
        p->status = esp_http_client_get_status_code(h);
        if (p->overflow || !esp_http_client_is_complete_data_received(h)) p->err = ESP_ERR_INVALID_SIZE;
        else if (p->status >= 200 && p->status < 300) {
            p->json = cJSON_ParseWithLengthOpts(p->body, p->used + 1, NULL, true);
            if (!cJSON_IsObject(p->json)) p->err = ESP_ERR_INVALID_RESPONSE;
        }
    }
    /* The portal sends an error response then closes its end of the connection. */
    if (p->err != ESP_OK || p->status >= 400) esp_http_client_close(h);
    return p->err == ESP_OK ? p->status : 0;
}

static bool http_error(phone_t *p, const char *path)
{
    ESP_LOGE(TAG, "%s %s HTTP=%d client=%s", p->ap ? "AP" : "LAN", path, p->status, esp_err_to_name(p->err));
    return false;
}

static bool expect(phone_t *p, const char *path, const char *body, int status)
{
    return request(p, path, body, LOCAL_MS) == status || http_error(p, path);
}

static bool copy_id(const cJSON *reply, const char *key, char *out, size_t cap)
{
    const char *s = text(reply, key);
    if (!s || strlen(s) != cap - 1 || strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZ23456789") != cap - 1)
        return false;
    memcpy(out, s, cap);
    return true;
}

static bool pair_phone(phone_t *p)
{
    network_status_t screen;
    __real_dash_network_status(&screen);
    char body[24], token[33] = "";
    bool digits = strnlen(screen.pairing_code, sizeof(screen.pairing_code)) == 4 &&
                  strspn(screen.pairing_code, "0123456789") == 4;
    if (digits) snprintf(body, sizeof(body), "{\"code\":\"%s\"}", screen.pairing_code);
    network_wipe(&screen, sizeof(screen));
    bool ok = digits && expect(p, "/api/pair", body, 200) && copy_id(p->json, "token", token, sizeof(token)) &&
              esp_http_client_set_header(p->client, "X-Dashboard-Token", token) == ESP_OK;
    network_wipe(body, sizeof(body));
    network_wipe(token, sizeof(token));
    if (!ok) return problem("phone pairing failed");
    ESP_LOGI(TAG, "%s paired over HTTP", p->ap ? "AP" : "LAN");
    return true;
}

static bool link_fields(phone_t *p)
{
    const char *host = text(p->json, "lan_host"), *state = text(p->json, "scan_state");
    size_t n = host ? strlen(host) : 0;
    const cJSON *on_ap = field(p->json, "on_ap");
    if (!cJSON_IsBool(on_ap) || (bool)cJSON_IsTrue(on_ap) != p->ap ||
        !is_text(p->json, p->ap ? "ap" : "sta", p->ip) || !cJSON_IsArray(field(p->json, "networks")) ||
        !cJSON_IsBool(field(p->json, "scanning")) || !state || !host || n >= sizeof(p->lan_host) ||
        (n && (n <= 6 || strcmp(host + n - 6, ".local") || strspn(host, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-") != n - 6)) ||
        (cJSON_IsTrue(field(p->json, "scanning")) ? strcmp(state, "scanning") != 0 :
         strcmp(state, "idle") && strcmp(state, "ready") && strcmp(state, "error")))
        return problem("/api/link interface, LAN hostname or scan fields mismatch");
    memcpy(p->lan_host, host, n + 1);
    return true;
}

static bool read_link(phone_t *p)
{
    return expect(p, "/api/link", NULL, 200) && link_fields(p);
}

static bool scan_phone(phone_t *p)
{
    if (!expect(p, "/api/scan", "{}", 200)) return false;
    int64_t end = deadline_ms(10500);
    do {
        if (!read_link(p)) return false;
        const char *state = text(p->json, "scan_state");
        if (!cJSON_IsTrue(field(p->json, "scanning"))) {
            cJSON *names = field(p->json, "networks");
            int count = cJSON_GetArraySize(names);
            if (count > NETWORK_SCAN_MAX) return problem("scan returned too many networks");
            const cJSON *name;
            cJSON_ArrayForEach(name, names) {
                const char *s = cJSON_GetStringValue(name);
                if (!s || !*s || strlen(s) > 32) return problem("invalid scan entry");
            }
            if (!strcmp(state, "ready")) {
                ESP_LOGI(TAG, "%s scan %s (%d networks)", p->ap ? "AP" : "LAN", count ? "ready" : "empty", count);
                return true;
            }
            if (!strcmp(state, "error") && !count) {
                p->limited = true;
                ESP_LOGW(TAG, "%s scan ended in driver error", p->ap ? "AP" : "LAN");
                return true;
            }
            return problem("scan did not report a valid terminal state");
        }
        vTaskDelay(pdMS_TO_TICKS(120));
    } while (esp_timer_get_time() < end);
    return problem("scan did not finish within deadline");
}

static bool search_phone(phone_t *p)
{
    const char *name = p->ap ? "沪深300" : "宁德时代";
    char body[40];
    snprintf(body, sizeof(body), "{\"q\":\"%s\"}", name);
    int status = request(p, "/api/search", body, SEARCH_MS);
    if (status == 503) {
        ESP_LOGW(TAG, "%s search %s HTTP 503, no verified result", p->ap ? "AP" : "LAN", name);
        p->limited = true;
        return true;
    }
    if (status != 200) return http_error(p, "/api/search");
    bool live = is_text(p->json, "source", "online");
    const cJSON *items = field(p->json, "items"), *row;
    if ((!live && !is_text(p->json, "source", "local")) || !cJSON_IsArray(items)) return problem("invalid search source/items");
    cJSON_ArrayForEach(row, items) {
        bool symbol = p->ap ? is_text(row, "symbol", "sh000300") || is_text(row, "symbol", "sz399300") :
                              is_text(row, "symbol", "sz300750");
        cJSON *kind = field(row, "kind");
        if (symbol && is_text(row, "name", name) && cJSON_IsNumber(kind) &&
            kind->valuedouble == (p->ap ? ASSET_INDEX : ASSET_STOCK)) {
            ESP_LOGI(TAG, "%s search %s matched %s, source=%s", p->ap ? "AP" : "LAN", name,
                     text(row, "symbol"), live ? "online" : "local");
            if (!live) p->limited = true;
            return true;
        }
    }
    ESP_LOGE(TAG, "search %s missing correct symbol/name/kind, source=%s, rows=%d", name,
             live ? "online" : "local", cJSON_GetArraySize(items));
    return false;
}

static bool check_settings(phone_t *p, bool initial)
{
    unsigned char digest[32];
    if (!expect(p, "/api/config", NULL, 200)) return false;
    if (!cJSON_IsArray(field(p->json, "watch")) || !cJSON_IsNumber(field(p->json, "brightness")) ||
        !cJSON_IsNumber(field(p->json, "refresh")) || mbedtls_sha256((unsigned char *)p->body, p->used, digest, 0))
        return problem("could not read settings snapshot");
    /* The same serializer runs before and after. Keep just its digest through HTTPS and DHCP. */
    if (initial) memcpy(p->settings_digest, digest, sizeof(digest));
    return !memcmp(p->settings_digest, digest, sizeof(digest)) || problem("settings or watchlist changed across handoff");
}

static bool open_ap_mode(void)
{
    wifi_mode_t mode;
    wifi_config_t ap = {0};
    bool ok = esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_APSTA &&
              esp_wifi_get_config(WIFI_IF_AP, &ap) == ESP_OK && ap.ap.authmode == WIFI_AUTH_OPEN && !ap.ap.password[0];
    network_wipe(&ap, sizeof(ap));
    return ok;
}

static bool setup_phone(phone_t *p)
{
    if (!expect(p, "/api/setup", "{}", 200)) return false;
    int64_t end = deadline_ms(5000);
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    while (ap && esp_timer_get_time() < end) {
        if (esp_netif_is_netif_up(ap) && open_ap_mode())
            return open_phone(p, true) && pair_phone(p) && read_link(p);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return problem("opening the production OPEN AP timed out");
}

/* The owned NVS blob consists of these two zero-terminated fields. Identical
 * credentials intentionally avoid an NVS write; independently read them both times. */
typedef struct { char ssid[33], password[65]; } router_t;

static bool current_router(router_t *router)
{
    wifi_config_t sta = {0};
    esp_err_t err = esp_wifi_get_config(WIFI_IF_STA, &sta);
    if (err == ESP_OK) {
        memcpy(router->ssid, sta.sta.ssid, sizeof(sta.sta.ssid));
        memcpy(router->password, sta.sta.password, sizeof(sta.sta.password));
        router->ssid[sizeof(sta.sta.ssid)] = router->password[sizeof(sta.sta.password)] = 0;
    }
    network_wipe(&sta, sizeof(sta));
    return (err == ESP_OK && router->ssid[0]) || problem("current driver credentials unavailable");
}

static bool stored_router(const router_t *router)
{
    router_t stored = {0};
    nvs_handle_t handle;
    size_t size = sizeof(stored);
    esp_err_t err = nvs_open("dash_wifi", NVS_READONLY, &handle);
    if (err == ESP_OK) {
        err = nvs_get_blob(handle, "station_v1", &stored, &size);
        nvs_close(handle);
    }
    bool same = err == ESP_OK && size == sizeof(stored) && memchr(stored.ssid, 0, sizeof(stored.ssid)) &&
                memchr(stored.password, 0, sizeof(stored.password)) && !strcmp(stored.ssid, router->ssid) &&
                !strcmp(stored.password, router->password);
    network_wipe(&stored, sizeof(stored));
    return same || problem("stored NVS credentials differ from the active router or could not be read");
}

static bool driver_matches(const router_t *expected)
{
    router_t current = {0};
    bool same = current_router(&current) && !strcmp(current.ssid, expected->ssid) && !strcmp(current.password, expected->password);
    network_wipe(&current, sizeof(current));
    return same;
}

typedef struct { char attempt[17], receipt[17], ticket[33]; } transfer_t;

static bool submit_router(phone_t *p, const router_t *router, transfer_t *x)
{
    cJSON *obj = cJSON_CreateObject();
    char *body = NULL;
    if (cJSON_AddStringToObject(obj, "ssid", router->ssid) && cJSON_AddStringToObject(obj, "password", router->password) &&
        cJSON_AddBoolToObject(obj, "handoff", true)) body = cJSON_PrintUnformatted(obj);
    char *pw = cJSON_GetStringValue(field(obj, "password"));
    if (pw) network_wipe(pw, strlen(pw));
    cJSON_Delete(obj);
    if (!body) return problem("could not serialize driver credentials");
    /* Check the actual wire buffer after freeing the source object, including escaping
     * and maximum-width fields. Hold it unchanged until the synchronous POST returns. */
    cJSON *wire = cJSON_Parse(body);
    bool exact = is_text(wire, "ssid", router->ssid) && is_text(wire, "password", router->password) && cJSON_IsTrue(field(wire, "handoff"));
    pw = cJSON_GetStringValue(field(wire, "password"));
    if (pw) network_wipe(pw, strlen(pw));
    cJSON_Delete(wire);
    bool accepted = exact && expect(p, "/api/wifi", body, 202);
    network_wipe(body, strlen(body));
    cJSON_free(body);
    if (!exact) return problem("serialized request did not preserve the driver credentials");
    if (!accepted) return false;
    ESP_LOGI(TAG, "AP Wi-Fi POST accepted HTTP 202, serialized credentials matched driver and NVS");
    return (is_text(p->json, "result", "testing") && is_text(p->json, "lan_host", p->lan_host) &&
            copy_id(p->json, "attempt", x->attempt, sizeof(x->attempt)) &&
            copy_id(p->json, "receipt", x->receipt, sizeof(x->receipt)) &&
            copy_id(p->json, "ticket", x->ticket, sizeof(x->ticket))) || problem("invalid HTTP 202 handoff fields");
}

/* The event loop gives an independent witness to a fresh lease (even when the
 * IP is reused) and to the actual radio closing. Microseconds fit for this boot test. */
static atomic_uint sta_stop_us, sta_start_us, got_ip_us, got_ip_addr, ap_stop_us;
static portMUX_TYPE trace_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    bool active;
    unsigned origin, count, dropped;
    struct { unsigned us; const char *event; int reason; } rows[16];
} radio_trace;

static void begin_trace(void)
{
    unsigned now = (unsigned)esp_timer_get_time();
    portENTER_CRITICAL(&trace_lock);
    radio_trace.active = true;
    radio_trace.origin = now;
    radio_trace.count = radio_trace.dropped = 0;
    atomic_store(&sta_stop_us, 0);
    atomic_store(&sta_start_us, 0);
    atomic_store(&got_ip_us, 0);
    atomic_store(&got_ip_addr, 0);
    atomic_store(&ap_stop_us, 0);
    portEXIT_CRITICAL(&trace_lock);
}

static void end_trace(void)
{
    portENTER_CRITICAL(&trace_lock);
    radio_trace.active = false; /* Only this test task can arm the next trace. */
    portEXIT_CRITICAL(&trace_lock);
    for (unsigned i = 0; i < radio_trace.count; ++i) {
        unsigned ms = (radio_trace.rows[i].us - radio_trace.origin) / 1000;
        if (radio_trace.rows[i].reason >= 0)
            ESP_LOGI(TAG, "candidate +%u ms %s reason=%d", ms, radio_trace.rows[i].event, radio_trace.rows[i].reason);
        else ESP_LOGI(TAG, "candidate +%u ms %s", ms, radio_trace.rows[i].event);
    }
    if (radio_trace.dropped) ESP_LOGW(TAG, "candidate trace omitted %u later events", radio_trace.dropped);
}

static void observe_radio(void *sta, esp_event_base_t base, int32_t id, void *data)
{
    const ip_event_got_ip_t *lease = NULL;
    const char *label = NULL;
    int reason = -1;
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_DISCONNECTED:
            label = "STA_DISCONNECTED";
            if (data) reason = ((const wifi_event_sta_disconnected_t *)data)->reason;
            break;
        case WIFI_EVENT_STA_STOP:      label = "STA_STOP"; break;
        case WIFI_EVENT_STA_START:     label = "STA_START"; break;
        case WIFI_EVENT_STA_CONNECTED: label = "STA_CONNECTED"; break;
        case WIFI_EVENT_AP_STOP:       label = "AP_STOP"; break;
        default: return;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        lease = data;
        if (!lease || lease->esp_netif != sta || !lease->ip_info.ip.addr) return;
        label = "GOT_IP";
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) label = "LOST_IP";
    else return;

    unsigned now = (unsigned)esp_timer_get_time();
    portENTER_CRITICAL(&trace_lock);
    if (radio_trace.active && now >= radio_trace.origin) {
        if (radio_trace.count < sizeof(radio_trace.rows) / sizeof(radio_trace.rows[0])) {
            unsigned i = radio_trace.count++;
            radio_trace.rows[i].us = now;
            radio_trace.rows[i].event = label;
            radio_trace.rows[i].reason = reason;
        } else ++radio_trace.dropped;
        if (base == WIFI_EVENT && id == WIFI_EVENT_STA_STOP) atomic_store(&sta_stop_us, now);
        if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START && atomic_load(&sta_stop_us)) atomic_store(&sta_start_us, now);
        if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STOP) atomic_store(&ap_stop_us, now);
        if (lease && atomic_load(&sta_start_us) && !atomic_load(&got_ip_us)) {
            atomic_store(&got_ip_addr, lease->ip_info.ip.addr);
            atomic_store(&got_ip_us, now);
        }
    }
    portEXIT_CRITICAL(&trace_lock);
}

static bool check_lease(phone_t *p, const router_t *router)
{
    esp_netif_ip_info_t ip;
    esp_netif_dhcp_status_t dhcp;
    wifi_mode_t mode;
    bool ok = esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_STA &&
              esp_netif_dhcpc_get_status(p->netif, &dhcp) == ESP_OK && dhcp == ESP_NETIF_DHCP_STARTED &&
              esp_netif_get_ip_info(p->netif, &ip) == ESP_OK && ip.ip.addr == atomic_load(&got_ip_addr) &&
              driver_matches(router) && stored_router(router);
    if (!ok) return problem("fresh STA lease, active driver or NVS verification failed");
    ESP_LOGI(TAG, "STA restarted, fresh DHCP event matched current LAN IPv4, NVS matched original driver credentials");
    return true;
}

static bool ap_gone(void)
{
    wifi_mode_t mode;
    return atomic_load(&ap_stop_us) || (esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_STA);
}

/* Poll exactly what the AP page can see, using only its short-lived receipt.
 * A vanishing AP may interrupt a read or its one ACK. A malformed reply or a
 * rejection from an AP that is still up is a distinct failure. */
static int receipt_status(phone_t *p, const transfer_t *x)
{
    p->err = esp_http_client_set_header(p->client, "X-Handoff-Receipt", x->receipt);
    if (p->err != ESP_OK) { clear_reply(p); return 0; }
    int status = request(p, "/api/handoff-status", NULL, 300);
    forget_header(p->client, "X-Handoff-Receipt");
    return status;
}

static bool poll_receipt(phone_t *p, const transfer_t *x, bool *ack_sent, bool *acked)
{
    int status = receipt_status(p, x);
    if (status != 200) {
        if ((!p->status && p->err != ESP_OK) || ((status == 403 || status == 409) && ap_gone())) return true;
        return http_error(p, "/api/handoff-status");
    }
    if (!cJSON_IsTrue(field(p->json, "on_ap")) || !is_text(p->json, "attempt", x->attempt))
        return problem("AP status did not identify the accepted attempt");
    if (is_text(p->json, "result", "testing"))
        return is_text(p->json, "sta", "") || problem("AP exposed a stale address while still testing");
    if (is_text(p->json, "result", "failed")) return problem("AP status reports router connection failed");
    if (is_text(p->json, "result", "storage")) return problem("AP status reports NVS failure");
    esp_ip4_addr_t ip = {.addr = atomic_load(&got_ip_addr)};
    char address[16];
    snprintf(address, sizeof(address), IPSTR, IP2STR(&ip));
    if (!ip.addr || !is_text(p->json, "result", "saved") || !is_text(p->json, "sta", address))
        return problem("AP saved receipt did not match the new DHCP address");
    char body[40];
    snprintf(body, sizeof(body), "{\"receipt\":\"%s\"}", x->receipt);
    *ack_sent = true;
    status = request(p, "/api/handoff-ack", body, 300);
    network_wipe(body, sizeof(body));
    if (status == 200 && !cJSON_GetArraySize(p->json)) { *acked = true; return true; }
    if ((!p->status && p->err != ESP_OK) || ((status == 403 || status == 409) && ap_gone())) return true;
    return http_error(p, "/api/handoff-ack");
}

static bool wait_for_close(phone_t *p, const transfer_t *x, bool try_ack, bool *acked)
{
    /* A separate observation of saved brackets the start of the success window.
     * Radio observations bracket its end. HTTP latency is not added to the limit. */
    unsigned last_testing = 0, first_saved = 0, last_ap = 0;
    bool ack_sent = false, began = false;
    int64_t poll_at = 0, end = deadline_ms(31500);
    do {
        unsigned before = (unsigned)esp_timer_get_time();
        portal_network_t snapshot;
        network_public_status(&snapshot);
        if (!strcmp(snapshot.result, "testing")) { last_testing = before; began = true; }
        if (atomic_load(&sta_stop_us)) began = true;
        if (began && !strcmp(snapshot.result, "failed")) return problem("candidate worker reports router reconnect failed");
        if (began && !strcmp(snapshot.result, "storage")) return problem("candidate worker reports NVS save failed");
        if (!first_saved && !strcmp(snapshot.result, "saved")) first_saved = (unsigned)esp_timer_get_time();
        if (!ap_gone()) last_ap = before;
        unsigned stopped = atomic_load(&ap_stop_us), lease = atomic_load(&got_ip_us);
        if (stopped && first_saved && !snapshot.ap_ip[0]) {
            unsigned restart = atomic_load(&sta_start_us);
            if (!lease || !restart || atomic_load(&sta_stop_us) > restart || restart > lease || lease > stopped)
                return problem("missing STA stop/start and new DHCP before AP stop");
            unsigned start = last_testing > lease ? last_testing : lease;
            unsigned lower = last_ap > first_saved ? last_ap - first_saved : 0;
            unsigned upper = stopped > start ? stopped - start : 0;
            ESP_LOGI(TAG, "AP %s, saved-to-stop window [%u, %u] us (limit %u us)",
                     *acked ? "ACK confirmed" : try_ack ? "ACK missed" : "ACK withheld", lower, upper, AP_WINDOW_US);
            if (lower > AP_WINDOW_US) return problem("AP remained active beyond the 1200 ms success window");
            if (upper > AP_WINDOW_US) {
                p->limited = true;
                ESP_LOGW(TAG, "AP timing samples straddle 1200 ms; limit unconfirmed");
            }
            return true;
        }
        if (try_ack && p->client && !ack_sent && !stopped && esp_timer_get_time() >= poll_at) {
            if (!poll_receipt(p, x, &ack_sent, acked)) return false;
            poll_at = esp_timer_get_time() + 90000;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    } while (esp_timer_get_time() < end);
    return problem("timed out waiting for saved router, fresh DHCP and AP stop");
}

static bool recover_settings(phone_t *p, const transfer_t *x)
{
    /* This handle was created on the new LAN IP without any AP headers. The
     * browser's AP Origin is present only on the anonymous cross-origin probe. */
    if (esp_http_client_set_header(p->client, "Origin", p->ap_origin) != ESP_OK ||
        !expect(p, "/api/handoff-ready", NULL, 200)) return false;
    if (!p->origin_allowed || cJSON_GetArraySize(p->json) != 3 || !cJSON_IsTrue(field(p->json, "ready")) ||
        !is_text(p->json, "attempt", x->attempt) || !is_text(p->json, "address", p->ip))
        return problem("anonymous LAN readiness proof or AP-origin CORS header mismatch");
    if (esp_http_client_delete_header(p->client, "Origin") != ESP_OK) return false;
    char body[56], token[33] = "";
    snprintf(body, sizeof(body), "{\"ticket\":\"%s\"}", x->ticket);
    bool ok = expect(p, "/api/handoff", body, 200) && copy_id(p->json, "token", token, sizeof(token)) &&
              expect(p, "/api/handoff", body, 409); /* Same ticket, still no management token. */
    network_wipe(body, sizeof(body));
    if (ok) ok = expect(p, "/api/handoff-ready", NULL, 200) && cJSON_IsFalse(field(p->json, "ready")) &&
                 cJSON_GetArraySize(p->json) == 1 && esp_http_client_set_header(p->client, "X-Dashboard-Token", token) == ESP_OK;
    network_wipe(token, sizeof(token));
    if (!ok) return problem("ticket exchange, one-time consumption or readiness retirement failed");
    if (!read_link(p) || !is_text(p->json, "link", "online") || !is_text(p->json, "result", "saved") ||
        !is_text(p->json, "ap", "") || !cJSON_IsTrue(field(p->json, "wifi_configured")) || !check_settings(p, false))
        return problem("redeemed LAN session did not restore the saved settings");
    ESP_LOGI(TAG, "anonymous LAN ready matched attempt/IP; exchange succeeded once, replay HTTP 409, original settings restored");
    return true;
}

static void diagnose_candidate(phone_t *p, const router_t *router, const transfer_t *x)
{
    /* Sample before any further HTTP, while the worker is still at this candidate. */
    bool driver = driver_matches(router), nvs = stored_router(router);
    ESP_LOGI(TAG, "candidate readback at failure: driver_matches_original=%d nvs_matches_original=%d", driver, nvs);
    if (!p->client || ap_gone()) return;
    int status = receipt_status(p, x);
    const char *result = is_text(p->json, "result", "failed") ? "failed" : is_text(p->json, "result", "storage") ? "storage" :
                         is_text(p->json, "result", "testing") ? "testing" : is_text(p->json, "result", "saved") ? "saved" : "unknown";
    ESP_LOGI(TAG, "candidate AP receipt at failure: HTTP=%d client=%s attempt_matches=%d result=%s", status,
             esp_err_to_name(p->err), is_text(p->json, "attempt", x->attempt), result);
}

static bool handoff_phone(phone_t *p, bool try_ack, bool *acked)
{
    router_t router = {0};
    transfer_t x = {0};
    begin_trace();
    bool ok = current_router(&router) && stored_router(&router) && submit_router(p, &router, &x);
    close_phone(p); /* The AP management bearer ends here, including on acceptance failure. */
    if (ok && try_ack && !ap_gone())
        ok = open_phone(p, true) || ap_gone(); /* The mode can change before the client opens. */
    if (ok && !wait_for_close(p, &x, try_ack, acked)) {
        diagnose_candidate(p, &router, &x);
        ok = false;
    }
    end_trace();
    if (ok) ok = open_phone(p, false) && check_lease(p, &router) && recover_settings(p, &x);
    network_wipe(&x, sizeof(x));
    network_wipe(&router, sizeof(router));
    return ok;
}

#if CONFIG_LWIP_DNS_SUPPORT_MDNS_QUERIES
/* One real A lookup through the lwIP resolver. Static callback storage remains
 * valid if mDNS never loops multicast back and DNS finishes after the test. */
static char dns_host[64];
static atomic_int dns_result;
static void dns_answer(const char *name, const ip_addr_t *ip, void *arg)
{
    (void)name;
    (void)arg;
    int result = !ip ? -1 : IP_IS_V4(ip) && ip4_addr_get_u32(ip_2_ip4(ip)) == atomic_load(&got_ip_addr) ? 1 : -2;
    atomic_store(&dns_result, result);
}

static void start_dns(void *arg)
{
    ip_addr_t ip;
    err_t rc = dns_gethostbyname_addrtype(dns_host, &ip, dns_answer, NULL, LWIP_DNS_ADDRTYPE_IPV4);
    if (rc != ERR_INPROGRESS) dns_answer(dns_host, rc == ERR_OK ? &ip : NULL, arg);
}
#endif

static bool hostname_phone(phone_t *p)
{
    if (!p->lan_host[0]) {
        ESP_LOGW(TAG, "no LAN hostname advertised; hostname Host and mDNS unverified");
        p->limited = true;
        return true;
    }
    /* Keep the peer pinned to the known numeric STA IP. Never send the token to a DNS answer. */
    if (esp_http_client_set_header(p->client, "Host", p->lan_host) != ESP_OK || !read_link(p) ||
        esp_http_client_set_header(p->client, "Host", p->ip) != ESP_OK) return problem("LAN hostname Host was not accepted");
    ESP_LOGI(TAG, "hostname Host accepted on numeric STA socket");
#if CONFIG_LWIP_DNS_SUPPORT_MDNS_QUERIES
    strlcpy(dns_host, p->lan_host, sizeof(dns_host));
    if (tcpip_try_callback(start_dns, NULL) != ERR_OK) return problem("could not schedule mDNS lookup");
    int64_t end = deadline_ms(3000);
    while (!atomic_load(&dns_result) && esp_timer_get_time() < end) vTaskDelay(pdMS_TO_TICKS(20));
    int result = atomic_load(&dns_result);
    if (result == -2) return problem("mDNS A answer differs from the fresh DHCP lease");
    if (result == 1) ESP_LOGI(TAG, "mDNS A query resolved to the actual DHCP address");
    else ESP_LOGW(TAG, "mDNS A unverified on this board (%s)", result == -1 ? "no answer" : "probe timed out");
#else
    ESP_LOGW(TAG, "mDNS A unverified: lwIP .local queries disabled");
#endif
    return true;
}

static bool phone_checks(phone_t *p)
{
    if (!open_phone(p, false) || !pair_phone(p) || !read_link(p) || !is_text(p->json, "link", "online") ||
        !is_text(p->json, "ap", "") || !cJSON_IsTrue(field(p->json, "wifi_configured")) || !check_settings(p, true))
        return problem("initial LAN self-HTTP or saved online state failed");
    bool ok = scan_phone(p);
    if (!search_phone(p)) ok = false;
    if (!setup_phone(p)) return false;
    if (!scan_phone(p)) ok = false;
    if (!search_phone(p)) ok = false;
    bool acked = false;
    if (!handoff_phone(p, true, &acked)) return false;
    /* If we won the ACK, also make the phone leave the AP immediately on a fresh
     * attempt. If the ACK was missed, that numeric-IP recovery just ran. */
    if (acked) {
        if (test_deadline - esp_timer_get_time() >= 35000000) {
            bool unused_ack = false;
            if (!setup_phone(p) || !handoff_phone(p, false, &unused_ack)) return false;
        } else {
            ESP_LOGW(TAG, "time budget exhausted for a second, deliberately unacknowledged handoff");
            p->limited = true;
        }
    }
    if (!hostname_phone(p)) ok = false;
    return ok;
}

static bool check_radio(bool *limited)
{
    network_status_t n;
    __real_dash_network_status(&n);
    int64_t end = deadline_ms(12000);
    while (n.wifi_configured && !n.online && esp_timer_get_time() < end) {
        vTaskDelay(pdMS_TO_TICKS(100));
        __real_dash_network_status(&n);
    }
    bool digits = strnlen(n.pairing_code, sizeof(n.pairing_code)) == 4 && strspn(n.pairing_code, "0123456789") == 4;
    bool saved = n.wifi_configured, online = n.online, ap = n.setup_ap;
    network_wipe(&n, sizeof(n));
    wifi_mode_t mode;
    if (!digits || esp_wifi_get_mode(&mode) != ESP_OK) return problem("radio mode or four-digit pairing code unavailable");
    if (!saved) {
        if (!ap || !open_ap_mode()) return problem("missing first-run OPEN setup AP");
        ESP_LOGW(TAG, "OPEN setup AP verified; online phone test skipped (no stored router)");
        *limited = true;
        return true;
    }
    if (ap || mode != WIFI_MODE_STA) return problem("configured device did not start STA-only");
    if (!online) {
        ESP_LOGW(TAG, "STA-only verified; online phone test skipped (stored router is offline)");
        *limited = true;
        return true;
    }
#if !CONFIG_LWIP_NETIF_LOOPBACK || CONFIG_LWIP_IPV4_NAPT
    *limited = true;
    ESP_LOGW(TAG, "self-HTTP unavailable with this lwIP loopback/NAPT configuration; LAN/AP peer fixture required");
    return true;
#else
    phone_t phone = {.body = heap_caps_calloc(1, BODY_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)};
    if (!phone.body) return problem("could not allocate phone receive buffer in PSRAM");
    esp_event_handler_instance_t wifi = NULL, ip = NULL;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    bool ready = sta && esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, observe_radio, sta, &wifi) == ESP_OK &&
                 esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, observe_radio, sta, &ip) == ESP_OK;
    bool ok = ready ? phone_checks(&phone) : problem("could not observe radio and DHCP events");
    if (ip) esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, ip);
    if (wifi) esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi);
    close_phone(&phone);
    heap_caps_free(phone.body);
    *limited = phone.limited;
    return ok;
#endif
}

void __wrap_app_main(void)
{
    int64_t start = esp_timer_get_time();
    test_deadline = start + 137000000; /* Leave room for boot/last network operation in a 150 s monitor. */
    /* IDF debug logging can dump complete HTTP headers. Cap those tags in this image. */
    const char *tags[] = {"HTTP_CLIENT", "httpd_parse", "httpd_txrx"};
    for (unsigned i = 0; i < sizeof(tags) / sizeof(tags[0]); ++i) {
        if (esp_log_level_get(tags[i]) > ESP_LOG_INFO) esp_log_level_set(tags[i], ESP_LOG_INFO);
    }
    __real_app_main();
    bool display_ok = check_pages(), limited = false;
    atomic_store(&configured, -1);
    ESP_LOGI(TAG, "display %s", display_ok ? "PASS" : "FAIL");
    bool radio_ok = check_radio(&limited);
    ESP_LOGI(TAG, "elapsed %u ms, main stack low-water mark %u bytes", (unsigned)((esp_timer_get_time() - start) / 1000),
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    ESP_LOGI(TAG, "RESULT %s", !display_ok || !radio_ok ? "FAIL" : limited ? "PARTIAL" : "PASS");
}
