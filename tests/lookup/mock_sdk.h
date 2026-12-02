#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct mock_response *esp_http_client_handle_t;
enum { HTTP_TRANSPORT_OVER_SSL = 1 };
typedef struct {
    const char *url;
    int transport_type;
    esp_err_t (*crt_bundle_attach)(void *);
    bool disable_auto_redirect, skip_cert_common_name_check;
    int timeout_ms, buffer_size, buffer_size_tx;
} esp_http_client_config_t;

int64_t esp_timer_get_time(void);
esp_err_t esp_crt_bundle_attach(void *conf);
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg);
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t client, int ms);
esp_err_t esp_http_client_open(esp_http_client_handle_t client, int content_len);
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t client);
int esp_http_client_get_status_code(esp_http_client_handle_t client);
int esp_http_client_read(esp_http_client_handle_t client, char *buffer, int len);
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t client);
void esp_http_client_cleanup(esp_http_client_handle_t client);
esp_err_t esp_http_client_get_and_clear_last_tls_error(esp_http_client_handle_t client, int *code, int *flags);

enum { MALLOC_CAP_INTERNAL = 1, MALLOC_CAP_SPIRAM = 2, MALLOC_CAP_8BIT = 4 };
typedef struct { size_t total_free_bytes, largest_free_block, minimum_free_bytes; } multi_heap_info_t;
void heap_caps_get_info(multi_heap_info_t *info, uint32_t caps);
void mock_log_warn(const char *tag, const char *format, ...);
#define ESP_LOGW mock_log_warn

typedef bool *SemaphoreHandle_t;
#define pdTRUE 1
#define pdPASS 1
#define pdMS_TO_TICKS(ms) ((uint32_t)(ms))
SemaphoreHandle_t xSemaphoreCreateBinary(void);
int xSemaphoreTake(SemaphoreHandle_t sem, uint32_t ticks);
void xSemaphoreGive(SemaphoreHandle_t sem);
void vSemaphoreDelete(SemaphoreHandle_t sem);
int xTaskCreate(void (*fn)(void *), const char *name, int stack, void *arg, int priority, void *handle);
void vTaskDelete(void *task);

struct mock_response {
    const char *url, *body;
    size_t bytes, used;
    int status, step_us;
    int64_t declared;
    bool complete, open_error, read_error;
};
void mock_begin(void);
struct mock_response *mock_reply(const char *url, const char *body);
void mock_fail_task(void);
void mock_fail_semaphore(void);
void mock_hold_worker(void);
void mock_run_held_worker(void);
void mock_finished(void);
