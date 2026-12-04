#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

/* Minimal SDK surface used by the actual Wi-Fi worker and HTTP handlers. */
typedef int esp_err_t;
enum { ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_INVALID_ARG = 2, ESP_ERR_INVALID_STATE,
       ESP_ERR_NO_MEM, ESP_ERR_NVS_NOT_FOUND, ESP_ERR_NVS_INVALID_LENGTH,
       ESP_ERR_NVS_TYPE_MISMATCH, ESP_ERR_TIMEOUT, ESP_ERR_WIFI_TIMEOUT };
#define ESP_LOGW(...) ((void)0)
#define CONFIG_MDNS_PREDEF_NETIF_STA 1
typedef pthread_mutex_t portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED PTHREAD_MUTEX_INITIALIZER
#define portENTER_CRITICAL(m) pthread_mutex_lock(m)
#define portEXIT_CRITICAL(m) pthread_mutex_unlock(m)
#define BIT0 1u
#define BIT1 2u
#define BIT2 4u
#define BIT3 8u
#define BIT4 16u
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdMS_TO_TICKS(ms) (ms)
#define portMAX_DELAY UINT32_MAX

typedef unsigned EventBits_t;
typedef unsigned *EventGroupHandle_t;
EventGroupHandle_t xEventGroupCreate(void);
#define xEventGroupSetBits(e, bits) (*(e) |= (bits))
#define xEventGroupClearBits(e, bits) (*(e) &= ~(bits))
#define xEventGroupGetBits(e) (*(e))
unsigned xEventGroupWaitBits(EventGroupHandle_t e, unsigned mask, int clear, int all, int timeout);
#define vEventGroupDelete(e) ((void)(e))
typedef void *TaskHandle_t;
int xTaskCreate(void (*fn)(void *), const char *name, int stack, void *arg, int prio, TaskHandle_t *out);
void xTaskNotifyGive(TaskHandle_t task);
void ulTaskNotifyTake(int clear, unsigned timeout);
void vTaskDelay(int ms);
#define vTaskDelete(t) ((void)(t))

int64_t esp_timer_get_time(void);
extern time_t mock_utc;
time_t mock_time(time_t *out);
#define time mock_time
enum { MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2 };
void *heap_caps_malloc(size_t size, unsigned caps);
extern bool mock_fail_list_alloc;
extern unsigned mock_list_allocations;
extern size_t mock_list_bytes;
void esp_fill_random(void *buf, size_t n);
size_t mock_strlcpy(char *dst, const char *src, size_t size);
#define strlcpy mock_strlcpy

typedef struct { uint32_t addr; } esp_ip4_addr_t;
typedef struct { esp_ip4_addr_t ip, netmask; } esp_netif_ip_info_t;
typedef struct { uint32_t addr; bool up; } esp_netif_t;
typedef struct { esp_netif_t *esp_netif; } ip_event_got_ip_t;
#define IPSTR "%u.%u.%u.%u"
#define IP2STR(p) (((p)->addr >> 24) & 255), (((p)->addr >> 16) & 255), (((p)->addr >> 8) & 255), ((p)->addr & 255)
#define esp_netif_init() ESP_OK
extern esp_netif_t mock_sta, mock_ap;
#define esp_netif_create_default_wifi_sta() (&mock_sta)
#define esp_netif_create_default_wifi_ap() (&mock_ap)
#define esp_netif_destroy_default_wifi(n) ((void)(n))
#define esp_netif_is_netif_up(n) ((n)->up)
esp_err_t esp_netif_get_ip_info(esp_netif_t *net, esp_netif_ip_info_t *info);
esp_err_t esp_netif_set_hostname(esp_netif_t *net, const char *hostname);
esp_err_t esp_netif_get_hostname(esp_netif_t *net, const char **hostname);
typedef void (*mdns_hostname_changed_cb_t)(const char *hostname, void *arg);
esp_err_t mdns_init(void);
void mdns_free(void);
esp_err_t mdns_register_hostname_changed_callback(mdns_hostname_changed_cb_t cb, void *arg);
esp_err_t mdns_hostname_set(const char *hostname);
typedef enum { MDNS_EVENT_DISABLE_IP4 = 1 << 5, MDNS_EVENT_DISABLE_IP6 = 1 << 6 } mdns_event_actions_t;
esp_err_t mdns_netif_action(esp_netif_t *net, mdns_event_actions_t action);
typedef struct { bool start, wait_for_sync; void (*sync_cb)(struct timeval *); } esp_sntp_config_t;
#define ESP_NETIF_SNTP_DEFAULT_CONFIG(server) ((esp_sntp_config_t){0})
#define esp_netif_sntp_init(cfg) ((void)(cfg), ESP_OK)
#define esp_netif_sntp_start() ((void)0)
#define esp_netif_sntp_deinit() ((void)0)

typedef int esp_event_base_t;
typedef void (*esp_event_handler_instance_t)(void *, esp_event_base_t, int32_t, void *);
enum { WIFI_EVENT = 1, IP_EVENT, ESP_EVENT_ANY_ID, IP_EVENT_STA_GOT_IP, IP_EVENT_STA_LOST_IP,
       WIFI_EVENT_STA_STOP, WIFI_EVENT_STA_START, WIFI_EVENT_STA_DISCONNECTED, WIFI_EVENT_SCAN_DONE };
typedef struct { uint8_t reason; } wifi_event_sta_disconnected_t;
enum { WIFI_REASON_UNSPECIFIED = 1, WIFI_REASON_AUTH_EXPIRE = 2, WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY = 4,
       WIFI_REASON_ASSOC_TOOMANY = 5, WIFI_REASON_BEACON_TIMEOUT = 200, WIFI_REASON_AUTH_FAIL = 202,
       WIFI_REASON_HANDSHAKE_TIMEOUT = 204, WIFI_REASON_ASSOC_COMEBACK_TIME_TOO_LONG = 208 };
#define esp_event_loop_create_default() ESP_OK
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int id, esp_event_handler_instance_t fn,
                                              void *arg, esp_event_handler_instance_t *out);
#define esp_event_handler_instance_unregister(base, id, handler) ((void)(handler))

enum { WIFI_STORAGE_RAM, WIFI_MODE_STA, WIFI_MODE_APSTA, WIFI_MODE_AP, WIFI_IF_STA, WIFI_IF_AP };
enum { WIFI_AUTH_OPEN, WIFI_AUTH_WPA2_PSK };
typedef struct { int nvs_enable; } wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() ((wifi_init_config_t){0})
typedef struct { unsigned char ssid[33]; } wifi_ap_record_t;
typedef union {
    struct { unsigned char ssid[32], password[64]; struct { int authmode; } threshold; } sta;
    struct { unsigned char ssid[32], password[64]; int authmode, channel, max_connection; } ap;
} wifi_config_t;
#define esp_wifi_init(cfg) ((void)(cfg), ESP_OK)
#define esp_wifi_set_storage(mode) ESP_OK
#define esp_wifi_deinit() ((void)0)
esp_err_t esp_wifi_set_mode(int mode);
esp_err_t esp_wifi_set_config(int iface, wifi_config_t *cfg);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_stop(void);
esp_err_t esp_wifi_connect(void);
esp_err_t esp_wifi_disconnect(void);
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap);
esp_err_t esp_wifi_get_mac(int iface, uint8_t mac[6]);
esp_err_t esp_wifi_scan_start(const void *config, bool block);
esp_err_t esp_wifi_scan_stop(void);
esp_err_t esp_wifi_scan_get_ap_num(uint16_t *number);
esp_err_t esp_wifi_scan_get_ap_record(wifi_ap_record_t *ap);
esp_err_t esp_wifi_clear_ap_list(void);

typedef int nvs_handle_t;
enum { NVS_READONLY, NVS_READWRITE };
esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *out);
esp_err_t nvs_get_blob(nvs_handle_t nvs, const char *key, void *data, size_t *size);
esp_err_t nvs_set_blob(nvs_handle_t nvs, const char *key, const void *data, size_t size);
esp_err_t nvs_commit(nvs_handle_t nvs);
void nvs_close(nvs_handle_t nvs);

typedef void *httpd_handle_t;
enum { HTTP_GET, HTTP_POST, HTTP_OPTIONS };
typedef struct {
    const char *uri, *host, *token, *body, *status;
    int method;
    size_t content_len, read;
} httpd_req_t;
typedef struct { const char *uri; int method; esp_err_t (*handler)(httpd_req_t *); } httpd_uri_t;
typedef struct { int stack_size, max_uri_handlers, max_req_hdr_len, recv_wait_timeout, send_wait_timeout;
                 bool lru_purge_enable; } httpd_config_t;
#define HTTPD_DEFAULT_CONFIG() ((httpd_config_t){0})
esp_err_t httpd_start(httpd_handle_t *server, httpd_config_t *cfg);
#define httpd_stop(s) ((void)(s))
esp_err_t httpd_register_uri_handler(httpd_handle_t server, const httpd_uri_t *route);
#define httpd_req_to_sockfd(r) 1
esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *key, const char *val);
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *type);
#define httpd_resp_set_status(r, value) ((r)->status = (value))
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *key, char *dst, size_t size);
int httpd_req_recv(httpd_req_t *r, char *dst, size_t size);
esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *msg);
esp_err_t httpd_resp_send(httpd_req_t *r, const char *buf, ptrdiff_t len);
int mock_getsockname(int fd, struct sockaddr *addr, socklen_t *len);
int mock_getpeername(int fd, struct sockaddr *addr, socklen_t *len);
#define getsockname mock_getsockname
#define getpeername mock_getpeername

/* Test controls. A tick runs exactly one production worker iteration. */
void mock_tick(void);
void mock_advance_ms(unsigned ms);
void mock_stop_worker(void);
void mock_got_ip(esp_netif_t *net, const char *associated_ssid, uint32_t addr);
void mock_drop_station(void);
void mock_drop_station_reason(uint8_t reason);
void mock_scan_results(const char *const *ssids, size_t count);
extern esp_err_t mock_scan_start_result, mock_scan_record_result;
extern unsigned mock_scan_starts;
extern uint8_t mock_sta_mac[6];
extern char mock_dhcp_hostname[32], mock_mdns_hostname[32];
extern bool mock_fail_mdns;
void mock_seed(const void *blob, size_t size);
extern size_t mock_stored_size;
extern char mock_selected_ssid[33];
extern unsigned mock_ap_starts, mock_connects, mock_sta_resets, mock_writes, mock_commits;
extern int mock_mode;
extern uint16_t mock_pin_sample;
extern bool mock_fail_start, mock_fail_commit, mock_fail_close, mock_fail_send;
extern void (*mock_during_send)(void);
extern bool mock_fail_portfolio_save;
extern void (*mock_before_portfolio_save)(void);
extern unsigned mock_portfolio_changes, mock_refreshes;
extern char mock_response[], mock_allow_origin[64], mock_policy[256];
extern const char *mock_origin, *mock_receipt, *mock_content_type, *mock_response_type;
int mock_preflight(esp_netif_t *net, const char *host, uint32_t peer, const char *path);
extern esp_err_t mock_send_result;
extern const char *mock_accept_encoding, *mock_market_stage;
extern char mock_content_encoding[16];
extern bool mock_have_quote;
extern double mock_quote_price, mock_quote_previous;
extern time_t mock_quote_asof;
extern unsigned mock_valuation_copies;
extern uint64_t mock_valuation_generation;
extern size_t mock_response_len;
int mock_request(esp_netif_t *net, const char *host, uint32_t peer, const char *token,
                 const char *path, const char *body);
