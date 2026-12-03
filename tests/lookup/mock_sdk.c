#include "mock_sdk.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct mock_response replies[6];
static unsigned queued, opened, closed, semaphores, open_errors, diagnostics;
static int64_t now;
static bool fail_sem, fail_task, delay_task;
static void (*held)(void *);
static void *held_arg;

void mock_begin(void)
{
    assert(opened == closed && opened == queued && !semaphores && !held);
    queued = opened = closed = open_errors = diagnostics = 0;
    now = 1000000;
}

struct mock_response *mock_reply(const char *url, const char *body)
{
    assert(queued < sizeof(replies) / sizeof(replies[0]));
    struct mock_response *r = &replies[queued++];
    *r = (struct mock_response){.url = url, .body = body, .bytes = strlen(body), .declared = (int64_t)strlen(body),
                                .status = 200, .step_us = 50, .complete = true};
    return r;
}

void mock_finished(void)
{
    assert(opened == queued && closed == opened && open_errors == diagnostics && !semaphores && !held);
}

int64_t esp_timer_get_time(void) { return now; }
esp_err_t esp_crt_bundle_attach(void *conf) { (void)conf; return ESP_OK; }

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    assert(opened < queued);
    struct mock_response *r = &replies[opened++];
    assert(!strcmp(r->url, cfg->url));
    assert(cfg->crt_bundle_attach == esp_crt_bundle_attach && cfg->transport_type == HTTP_TRANSPORT_OVER_SSL);
    assert(cfg->disable_auto_redirect && !cfg->skip_cert_common_name_check && cfg->timeout_ms > 0 && cfg->timeout_ms <= 4000);
    assert(cfg->buffer_size == 1024 && cfg->buffer_size_tx == 512);
    return r;
}

esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t client, int ms)
{
    assert(client && ms > 0 && ms <= 4000);
    return ESP_OK;
}

esp_err_t esp_http_client_open(esp_http_client_handle_t client, int content_len)
{
    assert(!content_len);
    now += client->step_us;
    if (client->open_error) ++open_errors;
    return client->open_error ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_http_client_get_and_clear_last_tls_error(esp_http_client_handle_t client, int *code, int *flags)
{
    assert(client->open_error && opened > closed);
    *code = 0x3000; *flags = 0;
    return 0x801a;
}

void heap_caps_get_info(multi_heap_info_t *info, uint32_t caps)
{
    assert(caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) || caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    size_t scale = (caps & MALLOC_CAP_SPIRAM) ? 100 : 1;
    *info = (multi_heap_info_t){21000 * scale, 12000 * scale, 5000 * scale};
}

void mock_log_warn(const char *tag, const char *format, ...)
{
    assert(!strcmp(tag, "lookup") && diagnostics < open_errors);
    ++diagnostics;
    char text[300], expected[300];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    const struct mock_response *r = &replies[opened - 1];
    const char *source = strstr(r->url, "eastmoney.com/") ? "eastmoney" :
                         strstr(r->url, "smartbox.gtimg.cn/") ? "tencent" : "tencent-quote";
    snprintf(expected, sizeof(expected), "open failed src=%s ms=%d http=0x%x esp_tls=0x801a mbedtls=0x3000 flags=0x0 "
             "internal=21000/12000->21000/12000 min=5000 psram=2100000/1200000->2100000/1200000 min=500000",
             source, r->step_us / 1000, (unsigned)ESP_FAIL);
    assert(n > 0 && (size_t)n < sizeof(text) && !strcmp(text, expected));
}

int64_t esp_http_client_fetch_headers(esp_http_client_handle_t client) { now += client->step_us; return client->declared; }
int esp_http_client_get_status_code(esp_http_client_handle_t client) { return client->status; }

int esp_http_client_read(esp_http_client_handle_t client, char *buffer, int len)
{
    now += client->step_us;
    assert(len > 0 && len <= 512);
    if (client->read_error) return -1;
    size_t n = client->bytes - client->used;
    if (n > (size_t)len) n = (size_t)len;
    if (n > 91) n = 91; /* Split inside strings and UTF-8 sequences. */
    memcpy(buffer, client->body + client->used, n);
    client->used += n;
    return (int)n;
}

bool esp_http_client_is_complete_data_received(esp_http_client_handle_t client) { return client->complete; }
void esp_http_client_cleanup(esp_http_client_handle_t client) { assert(client); ++closed; }

void mock_fail_task(void) { fail_task = true; }
void mock_fail_semaphore(void) { fail_sem = true; }
void mock_hold_worker(void) { delay_task = true; }

void mock_run_held_worker(void)
{
    assert(held);
    void (*fn)(void *) = held;
    held = NULL;
    fn(held_arg);
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    if (fail_sem) { fail_sem = false; return NULL; }
    ++semaphores;
    SemaphoreHandle_t sem = calloc(1, sizeof(*sem));
    assert(sem);
    return sem;
}

int xSemaphoreTake(SemaphoreHandle_t sem, uint32_t ticks)
{
    assert(ticks > 0 && ticks <= 4500);
    if (!*sem) { now += (int64_t)ticks * 1000; return 0; }
    *sem = false;
    return pdTRUE;
}

void xSemaphoreGive(SemaphoreHandle_t sem) { assert(sem && !*sem); *sem = true; }
void vSemaphoreDelete(SemaphoreHandle_t sem) { assert(sem && semaphores); --semaphores; free(sem); }

int xTaskCreate(void (*fn)(void *), const char *name, int stack, void *arg, int priority, void *handle)
{
    (void)name; (void)stack; (void)priority; (void)handle;
    if (fail_task) { fail_task = false; return 0; }
    if (delay_task) { assert(!held); held = fn; held_arg = arg; delay_task = false; }
    else fn(arg);
    return pdPASS;
}

void vTaskDelete(void *task) { assert(!task); }

/* The linked production market parser also contains calendar-based session logic. */
int calendar_day(int year, int month, int day) { (void)year; (void)month; (void)day; abort(); }
