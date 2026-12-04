#include "mock_sdk.h"
#include "dashboard.h"
#include "portfolio_summary.h"
#include "lookup.h"
#include "calendar.h"
#include "cJSON.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static pthread_mutex_t scheduler = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static pthread_t thread;
static unsigned requested, completed;
static bool stopped;
static void (*worker)(void *);
static int64_t clock_us;
static unsigned event_bits;
static esp_event_handler_instance_t wifi_handler, ip_handler;

static void wait_for_tick(void)
{
    while (requested == completed && !stopped) pthread_cond_wait(&changed, &scheduler);
    if (stopped) {
        pthread_mutex_unlock(&scheduler);
        pthread_exit(NULL);
    }
}

int xTaskCreate(void (*fn)(void *), const char *name, int stack, void *arg, int prio, TaskHandle_t *out)
{
    assert(!arg && !worker);
    worker = fn;
    *out = &thread;
    return pdPASS;
}

static void *run_worker(void *arg) { worker(arg); return NULL; }
void xTaskNotifyGive(TaskHandle_t task) { assert(!pthread_create(&thread, NULL, run_worker, NULL)); }
void ulTaskNotifyTake(int clear, unsigned timeout)
{
    pthread_mutex_lock(&scheduler);
    wait_for_tick();
    pthread_mutex_unlock(&scheduler);
}
void vTaskDelay(int ms)
{
    pthread_mutex_lock(&scheduler);
    mock_advance_ms(ms);
    ++completed;
    pthread_cond_broadcast(&changed);
    wait_for_tick();
    pthread_mutex_unlock(&scheduler);
}
void mock_tick(void)
{
    pthread_mutex_lock(&scheduler);
    ++requested;
    pthread_cond_broadcast(&changed);
    while (requested != completed) pthread_cond_wait(&changed, &scheduler);
    pthread_mutex_unlock(&scheduler);
}
void mock_stop_worker(void)
{
    pthread_mutex_lock(&scheduler);
    stopped = true;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&scheduler);
    assert(!pthread_join(thread, NULL));
}
void mock_advance_ms(unsigned ms) { clock_us += 1000LL * ms; }
int64_t esp_timer_get_time(void) { return clock_us; }
time_t mock_utc = 1796176800;
time_t mock_time(time_t *out)
{
    if (out) *out = mock_utc;
    return mock_utc;
}
EventGroupHandle_t xEventGroupCreate(void) { event_bits = 0; return &event_bits; }
unsigned xEventGroupWaitBits(EventGroupHandle_t e, unsigned mask, int clear, int all, int timeout)
{
    unsigned result = *e & mask;
    if (clear) *e &= ~mask;
    return result;
}

size_t mock_strlcpy(char *dst, const char *src, size_t size)
{
    size_t len = strlen(src);
    if (size) {
        size_t n = len < size ? len : size - 1;
        memcpy(dst, src, n);
        dst[n] = '\0';
    }
    return len;
}

bool mock_fail_list_alloc;
unsigned mock_list_allocations;
size_t mock_list_bytes;
void *heap_caps_malloc(size_t size, unsigned caps)
{
    assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (mock_fail_list_alloc) { mock_fail_list_alloc = false; return NULL; }
    ++mock_list_allocations;
    mock_list_bytes = size;
    return malloc(size);
}

esp_netif_t mock_sta, mock_ap = {.addr = 0xc0a80401};
int mock_mode;
unsigned mock_ap_starts, mock_connects, mock_sta_resets;
char mock_selected_ssid[33];
bool mock_fail_start, mock_fail_close;
static char associated[33];
static bool radio_running, ap_configured;
uint16_t mock_pin_sample = 7;

void esp_fill_random(void *buf, size_t n)
{
    static bool rejected_sample;
    static unsigned sequence;
    assert(radio_running);
    if (n == sizeof(mock_pin_sample)) {
        uint16_t value = rejected_sample ? mock_pin_sample : UINT16_MAX;
        rejected_sample = true;
        memcpy(buf, &value, n);
    } else {
        for (size_t i = 0; i < n; ++i) {
            sequence = sequence * 1664525u + 1013904223u;
            ((uint8_t *)buf)[i] = (uint8_t)(sequence >> 24);
        }
    }
}

esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int id, esp_event_handler_instance_t fn,
                                              void *arg, esp_event_handler_instance_t *out)
{
    if (base == WIFI_EVENT) wifi_handler = fn;
    else ip_handler = fn;
    *out = fn;
    return ESP_OK;
}

esp_err_t esp_netif_get_ip_info(esp_netif_t *net, esp_netif_ip_info_t *info)
{
    info->ip.addr = net->addr;
    info->netmask.addr = 0xffffff00;
    return ESP_OK;
}

uint8_t mock_sta_mac[6] = {0x02, 0x11, 0x22, 0xab, 0xcd, 0xef};
char mock_dhcp_hostname[32], mock_mdns_hostname[32];
bool mock_fail_mdns;
static mdns_hostname_changed_cb_t hostname_changed;
static void *hostname_arg;

esp_err_t esp_wifi_get_mac(int iface, uint8_t mac[6])
{
    assert(iface == WIFI_IF_STA && mock_sta.up);
    memcpy(mac, mock_sta_mac, sizeof(mock_sta_mac));
    return ESP_OK;
}
esp_err_t esp_netif_set_hostname(esp_netif_t *net, const char *hostname)
{
    assert(net == &mock_sta && strlen(hostname) < sizeof(mock_dhcp_hostname));
    strcpy(mock_dhcp_hostname, hostname);
    return ESP_OK;
}
esp_err_t esp_netif_get_hostname(esp_netif_t *net, const char **hostname)
{
    assert(net == &mock_sta);
    *hostname = mock_dhcp_hostname;
    return ESP_OK;
}
esp_err_t mdns_init(void) { return mock_fail_mdns ? ESP_FAIL : ESP_OK; }
esp_err_t mdns_register_hostname_changed_callback(mdns_hostname_changed_cb_t cb, void *arg)
{
    hostname_changed = cb;
    hostname_arg = arg;
    return ESP_OK;
}
esp_err_t mdns_hostname_set(const char *hostname)
{
    assert(strlen(hostname) < sizeof(mock_mdns_hostname));
    strcpy(mock_mdns_hostname, hostname);
    if (hostname_changed) hostname_changed(mock_mdns_hostname, hostname_arg);
    return ESP_OK;
}
esp_err_t mdns_netif_action(esp_netif_t *net, mdns_event_actions_t action)
{
    assert(net == &mock_sta && action == (MDNS_EVENT_DISABLE_IP4 | MDNS_EVENT_DISABLE_IP6));
    return ESP_OK;
}
void mdns_free(void)
{
    hostname_changed = NULL;
    mock_mdns_hostname[0] = 0;
}

static void update_interfaces(void)
{
    bool ap_up = radio_running && (mock_mode == WIFI_MODE_APSTA || mock_mode == WIFI_MODE_AP);
    if (ap_up && !mock_ap.up) {
        assert(ap_configured); /* Catch even a transient unexpected first beacon. */
        ++mock_ap_starts;
    }
    mock_ap.up = ap_up;
    mock_sta.up = radio_running && mock_mode != WIFI_MODE_AP;
    if (!mock_sta.up) {
        mock_sta.addr = 0;
        associated[0] = '\0';
    }
}

esp_err_t esp_wifi_start(void)
{
    if (mock_fail_start) return ESP_FAIL;
    radio_running = true;
    update_interfaces();
    return ESP_OK;
}
esp_err_t esp_wifi_stop(void)
{
    radio_running = false;
    update_interfaces();
    return ESP_OK;
}
esp_err_t esp_wifi_set_mode(int mode)
{
    if (mock_fail_close && mock_ap.up && mode == WIFI_MODE_STA) {
        mock_fail_close = false;
        return ESP_FAIL;
    }
    bool sta_was_up = mock_sta.up;
    mock_mode = mode;
    update_interfaces();
    if (sta_was_up && !mock_sta.up) {
        ++mock_sta_resets;
        assert(wifi_handler);
        wifi_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_STOP, NULL);
    } else if (!sta_was_up && mock_sta.up && wifi_handler) {
        wifi_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_START, NULL);
    }
    return ESP_OK;
}
esp_err_t esp_wifi_set_config(int iface, wifi_config_t *cfg)
{
    if (iface == WIFI_IF_AP) {
        assert(mock_mode == WIFI_MODE_APSTA && !mock_ap.up);
        assert(cfg->ap.authmode == WIFI_AUTH_OPEN && !cfg->ap.password[0]);
        assert(!strncmp((char *)cfg->ap.ssid, "A-Board-", 8));
        ap_configured = true;
    } else {
        memcpy(mock_selected_ssid, cfg->sta.ssid, 32);
        mock_selected_ssid[32] = '\0';
        assert(cfg->sta.threshold.authmode == (cfg->sta.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN));
    }
    return ESP_OK;
}
esp_err_t esp_wifi_connect(void) { assert(mock_sta.up); ++mock_connects; return ESP_OK; }
esp_err_t esp_wifi_disconnect(void) { mock_sta.addr = 0; associated[0] = '\0'; return ESP_OK; }
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap)
{
    if (!associated[0]) return ESP_FAIL;
    strcpy((char *)ap->ssid, associated);
    return ESP_OK;
}
void mock_got_ip(esp_netif_t *net, const char *associated_ssid, uint32_t addr)
{
    if (net == &mock_sta) {
        strcpy(associated, associated_ssid);
        mock_sta.addr = addr;
    }
    ip_event_got_ip_t event = {.esp_netif = net};
    ip_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &event);
}
void mock_drop_station_reason(uint8_t reason)
{
    esp_wifi_disconnect();
    wifi_event_sta_disconnected_t event = {.reason = reason};
    wifi_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &event);
}
void mock_drop_station(void) { mock_drop_station_reason(WIFI_REASON_UNSPECIFIED); }

esp_err_t mock_scan_start_result, mock_scan_record_result;
unsigned mock_scan_starts;
static wifi_ap_record_t scan_records[32];
static unsigned scan_count, scan_index;

void mock_scan_results(const char *const *ssids, size_t count)
{
    assert(count <= sizeof(scan_records) / sizeof(scan_records[0]));
    for (size_t i = 0; i < count; ++i) {
        assert(strlen(ssids[i]) < sizeof(scan_records[i].ssid));
        strcpy((char *)scan_records[i].ssid, ssids[i]);
    }
    scan_count = (unsigned)count;
    scan_index = 0;
}
esp_err_t esp_wifi_scan_start(const void *config, bool block)
{
    assert(!config && block && mock_sta.up);
    ++mock_scan_starts;
    esp_err_t err = mock_scan_start_result;
    mock_scan_start_result = ESP_OK;
    return err;
}
esp_err_t esp_wifi_scan_stop(void) { return ESP_OK; }
esp_err_t esp_wifi_scan_get_ap_num(uint16_t *number) { *number = (uint16_t)scan_count; return ESP_OK; }
esp_err_t esp_wifi_scan_get_ap_record(wifi_ap_record_t *ap)
{
    esp_err_t err = mock_scan_record_result;
    mock_scan_record_result = ESP_OK;
    if (err != ESP_OK) return err;
    if (scan_index >= scan_count) return ESP_FAIL;
    *ap = scan_records[scan_index++];
    return ESP_OK;
}
esp_err_t esp_wifi_clear_ap_list(void)
{
    scan_count = scan_index = 0;
    return ESP_OK;
}

/* The disk contains the same station_v1 blob as old installations. Staged NVS
 * writes become visible only after commit. Closing a handle discards its stage. */
static unsigned char disk[160], staged[160];
size_t mock_stored_size;
static size_t staged_size;
unsigned mock_writes, mock_commits;
bool mock_fail_commit;
void mock_seed(const void *blob, size_t size)
{
    assert(size <= sizeof(disk));
    memcpy(disk, blob, size);
    mock_stored_size = size;
}
esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *out)
{
    assert(!strcmp(name, "dash_wifi"));
    if (mode == NVS_READONLY && !mock_stored_size) return ESP_ERR_NVS_NOT_FOUND;
    *out = mode;
    return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t nvs, const char *key, void *data, size_t *size)
{
    assert(!strcmp(key, "station_v1"));
    if (*size < mock_stored_size) return ESP_ERR_NVS_INVALID_LENGTH;
    memcpy(data, disk, mock_stored_size);
    *size = mock_stored_size;
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t nvs, const char *key, const void *data, size_t size)
{
    assert(nvs == NVS_READWRITE && !strcmp(key, "station_v1") && size <= sizeof(staged));
    memcpy(staged, data, size);
    staged_size = size;
    ++mock_writes;
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t nvs)
{
    if (mock_fail_commit) { mock_fail_commit = false; return ESP_FAIL; }
    mock_seed(staged, staged_size);
    ++mock_commits;
    return ESP_OK;
}
void nvs_close(nvs_handle_t nvs) { staged_size = 0; }

const char mock_page[] __asm__("_binary_portal_html_start") =
#include "portal_page.inc"
;
const security_t dash_indices[3] = {0};
const char *mock_market_stage = "交易中";
const char *dash_market_stage(time_t now) { (void)now; return mock_market_stage; }
void dash_board_time_synced(void) {}
static dash_config_t dashboard_config = {.revision = 1, .refresh_sec = 5, .brightness = 65};
void dash_config_get(dash_config_t *out) { *out = dashboard_config; }
esp_err_t dash_config_replace(const dash_config_t *old, const dash_config_t *next)
{
    if (old && old->revision != dashboard_config.revision) return ESP_ERR_INVALID_STATE;
    dashboard_config = *next;
    ++dashboard_config.revision;
    return ESP_OK;
}
static dash_portfolio_t dashboard_portfolio = {.revision = 1};
bool mock_fail_portfolio_save;
void (*mock_before_portfolio_save)(void);
void dash_portfolio_get(dash_portfolio_t *out) { *out = dashboard_portfolio; }
esp_err_t dash_portfolio_replace(const dash_portfolio_t *old, const dash_portfolio_t *next)
{
    if (mock_before_portfolio_save) {
        void (*other_writer)(void) = mock_before_portfolio_save;
        mock_before_portfolio_save = NULL;
        other_writer();
    }
    if (old && old->revision != dashboard_portfolio.revision) return ESP_ERR_INVALID_STATE;
    if (mock_fail_portfolio_save) { mock_fail_portfolio_save = false; return ESP_FAIL; }
    dashboard_portfolio = *next;
    ++dashboard_portfolio.revision;
    return ESP_OK;
}
unsigned mock_portfolio_changes, mock_refreshes;
void dash_data_portfolio_changed(void) { ++mock_portfolio_changes; }
void dash_data_refresh(void) { ++mock_refreshes; }
bool mock_have_quote;
double mock_quote_price, mock_quote_previous;
time_t mock_quote_asof;
bool dash_quote_get(const char *sym, quote_t *out)
{
    (void)sym;
    if (!mock_have_quote) return false;
    *out = (quote_t){.price = mock_quote_price, .previous = mock_quote_previous, .asof = mock_quote_asof};
    return true;
}
uint64_t mock_valuation_generation;
unsigned mock_valuation_copies;
bool dash_valuation_read(valuation_version_t *version, bool force, valuation_book_t *book)
{
    if (!force && version->portfolio == dashboard_portfolio.revision && version->quotes == mock_valuation_generation) return false;
    ++mock_valuation_copies;
    version->portfolio = dashboard_portfolio.revision;
    version->quotes = mock_valuation_generation;
    book->count = dashboard_portfolio.count;
    book->cash_cent = dashboard_portfolio.cash_cent;
    for (int i = 0; i < book->count; ++i) {
        const position_t *p = &dashboard_portfolio.items[i];
        valuation_row_t *r = &book->rows[i];
        *r = (valuation_row_t){.shares=p->shares, .cost_milli=p->cost_milli, .updated_at=p->updated_at,
                               .asof=mock_have_quote ? mock_quote_asof : 0,
                               .price=mock_have_quote ? mock_quote_price : 0, .previous=mock_quote_previous};
        memcpy(r->symbol, p->security.symbol, sizeof(r->symbol));
    }
    return true;
}
bool dash_lookup(const char *sym, char hex[129], double *price, time_t *ts) { return false; }
esp_err_t calendar_import(int year, const char *dates) { return ESP_OK; }

static const httpd_uri_t *routes[24];
static unsigned route_count;
static uint32_t local_ip, peer_ip;
char mock_response[sizeof(mock_page) > 24576 ? sizeof(mock_page) : 24576], mock_allow_origin[64], mock_policy[256];
const char *mock_accept_encoding;
char mock_content_encoding[16];
const char *mock_origin, *mock_receipt, *mock_content_type = "application/json", *mock_response_type;
esp_err_t mock_send_result;
size_t mock_response_len;
bool mock_fail_send;
void (*mock_during_send)(void);
esp_err_t httpd_start(httpd_handle_t *server, httpd_config_t *cfg) { *server = routes; return ESP_OK; }
esp_err_t httpd_register_uri_handler(httpd_handle_t server, const httpd_uri_t *route)
{
    assert(route_count < sizeof(routes) / sizeof(routes[0]));
    routes[route_count++] = route;
    return ESP_OK;
}
static int socket_address(uint32_t ip, struct sockaddr *addr, socklen_t *len)
{
    assert(*len >= (socklen_t)sizeof(struct sockaddr_in));
    struct sockaddr_in v4 = {.sin_family = AF_INET};
    v4.sin_addr.s_addr = ip;
    memcpy(addr, &v4, sizeof(v4));
    *len = sizeof(v4);
    return 0;
}
int mock_getsockname(int fd, struct sockaddr *addr, socklen_t *len) { return socket_address(local_ip, addr, len); }
int mock_getpeername(int fd, struct sockaddr *addr, socklen_t *len) { return socket_address(peer_ip, addr, len); }
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *key, char *dst, size_t size)
{
    const char *value = !strcmp(key, "Host") ? r->host : !strcmp(key, "Content-Type") ? mock_content_type :
                        !strcmp(key, "Origin") ? mock_origin : !strcmp(key, "X-Handoff-Receipt") ? mock_receipt :
                        !strcmp(key, "X-Dashboard-Token") ? r->token :
                        !strcmp(key, "Accept-Encoding") ? mock_accept_encoding : NULL;
    if (!value || strlen(value) >= size) return ESP_FAIL;
    strcpy(dst, value);
    return ESP_OK;
}
int httpd_req_recv(httpd_req_t *r, char *dst, size_t size)
{
    size_t n = r->content_len - r->read;
    if (n > size) n = size;
    if (n > 7) n = 7; /* Real handlers must also accept chunked socket reads. */
    memcpy(dst, r->body + r->read, n);
    r->read += n;
    return (int)n;
}
esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *msg)
{
    if (mock_during_send) mock_during_send();
    if (mock_fail_send) { mock_fail_send = false; return ESP_FAIL; }
    assert(strlen(msg) < sizeof(mock_response));
    mock_response_len = strlen(msg);
    strcpy(mock_response, msg);
    return ESP_OK;
}
esp_err_t httpd_resp_send(httpd_req_t *r, const char *buf, ptrdiff_t len)
{
    if (mock_during_send) mock_during_send();
    if (mock_fail_send) { mock_fail_send = false; return ESP_FAIL; }
    assert(len >= 0 && (size_t)len < sizeof(mock_response));
    mock_response_len = (size_t)len;
    memcpy(mock_response, buf, (size_t)len);
    mock_response[len] = '\0';
    return ESP_OK;
}
esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type)
{
    mock_response_type = type;
    return ESP_OK;
}
esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *key, const char *value)
{
    if (!strcmp(key, "Access-Control-Allow-Origin")) strlcpy(mock_allow_origin, value, sizeof(mock_allow_origin));
    if (!strcmp(key, "Content-Security-Policy")) strlcpy(mock_policy, value, sizeof(mock_policy));
    if (!strcmp(key, "Content-Encoding")) strlcpy(mock_content_encoding, value, sizeof(mock_content_encoding));
    return ESP_OK;
}

static int dispatch(esp_netif_t *net, const char *host, uint32_t peer, const char *token,
                    const char *path, const char *body, int method)
{
    httpd_req_t req = {.method = method, .uri = path, .host = host,
                       .token = token, .body = body, .content_len = body ? strlen(body) : 0, .status = "200 OK"};
    local_ip = net->addr;
    peer_ip = peer;
    mock_response_type = "text/html";
    mock_response[0] = mock_allow_origin[0] = mock_policy[0] = mock_content_encoding[0] = '\0';
    for (unsigned i = 0; i < route_count; ++i) {
        if (routes[i]->method == req.method && !strcmp(routes[i]->uri, path)) {
            mock_send_result = routes[i]->handler(&req);
            return atoi(req.status);
        }
    }
    return 404;
}

int mock_request(esp_netif_t *net, const char *host, uint32_t peer, const char *token,
                 const char *path, const char *body)
{
    return dispatch(net, host, peer, token, path, body, body ? HTTP_POST : HTTP_GET);
}

int mock_preflight(esp_netif_t *net, const char *host, uint32_t peer, const char *path)
{
    return dispatch(net, host, peer, NULL, path, NULL, HTTP_OPTIONS);
}
