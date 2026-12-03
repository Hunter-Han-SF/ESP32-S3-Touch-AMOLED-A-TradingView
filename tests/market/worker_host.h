#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "esp_err.h"

/* The test delivers task notifications during simulated waits and HTTP calls. */
typedef uint32_t TickType_t;
typedef void *TaskHandle_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(mux) ((void)(mux))
#define portEXIT_CRITICAL(mux) ((void)(mux))
#define pdTRUE 1
#define configTICK_RATE_HZ 1000
#define pdMS_TO_TICKS(ms) ((TickType_t)((ms) * configTICK_RATE_HZ / 1000))
int xTaskCreate(void (*fn)(void *), const char *name, unsigned stack, void *arg, int priority, TaskHandle_t *task);
void xTaskNotifyGive(TaskHandle_t task);
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks);
int64_t esp_timer_get_time(void);
time_t worker_time(time_t *out);
#define time worker_time

#define ESP_LOGE(tag, ...) fprintf(stderr, __VA_ARGS__)
#define heap_caps_calloc(count, size, caps) calloc(count, size)

typedef struct fake_http *esp_http_client_handle_t;
typedef struct { int event_id; const char *header_key, *header_value; } esp_http_client_event_t;
enum { HTTP_EVENT_ON_HEADER = 1, HTTP_TRANSPORT_OVER_SSL = 2 };
typedef struct {
    const char *url, *user_agent;
    esp_err_t (*crt_bundle_attach)(void *);
    esp_err_t (*event_handler)(esp_http_client_event_t *);
    int transport_type, timeout_ms, buffer_size, buffer_size_tx;
    bool disable_auto_redirect;
} esp_http_client_config_t;
esp_err_t esp_crt_bundle_attach(void *config);
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config);
esp_err_t esp_http_client_set_url(esp_http_client_handle_t client, const char *url);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t client, const char *key, const char *value);
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t client, int ms);
esp_err_t esp_http_client_open(esp_http_client_handle_t client, int length);
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t client);
int esp_http_client_get_status_code(esp_http_client_handle_t client);
int esp_http_client_read(esp_http_client_handle_t client, char *buffer, int length);
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t client);
void esp_http_client_cleanup(esp_http_client_handle_t client);
