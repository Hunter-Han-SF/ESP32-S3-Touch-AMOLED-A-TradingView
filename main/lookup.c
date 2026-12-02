#include "lookup.h"
#include "lookup_parse.h"
#include "market_parse.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

enum { SEARCH_TOTAL_MS = 4500, SEARCH_ATTEMPT_MS = 2600 };

static bool set_remaining(esp_http_client_handle_t client, int64_t deadline)
{
    int64_t us = deadline - esp_timer_get_time();
    return us > 0 && esp_http_client_set_timeout_ms(client, (int)((us + 999) / 1000)) == ESP_OK;
}

/* Endpoints are fixed labels. The URL and user-supplied text never enter diagnostics. */
static bool open_https(esp_http_client_handle_t client, const char *source, int64_t deadline)
{
    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const uint32_t external = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    multi_heap_info_t int_before, ext_before;
    heap_caps_get_info(&int_before, internal);
    heap_caps_get_info(&ext_before, external);
    if (!set_remaining(client, deadline)) return false;
    int64_t start = esp_timer_get_time();
    esp_err_t err = esp_http_client_open(client, 0);
    if (err == ESP_OK) return true;

    int code = 0, flags = 0;
    esp_err_t tls = esp_http_client_get_and_clear_last_tls_error(client, &code, &flags);
    multi_heap_info_t int_after, ext_after;
    heap_caps_get_info(&int_after, internal);
    heap_caps_get_info(&ext_after, external);
    /* Each pair is free bytes / largest block. The minimum is the IDF lifetime low-water mark. */
    ESP_LOGW("lookup", "open failed src=%s ms=%ld http=0x%x esp_tls=0x%x mbedtls=0x%x flags=0x%x "
             "internal=%zu/%zu->%zu/%zu min=%zu psram=%zu/%zu->%zu/%zu min=%zu",
             source, (long)((esp_timer_get_time() - start) / 1000), (unsigned)err, (unsigned)tls,
             (unsigned)code, (unsigned)flags, int_before.total_free_bytes, int_before.largest_free_block,
             int_after.total_free_bytes, int_after.largest_free_block, int_after.minimum_free_bytes,
             ext_before.total_free_bytes, ext_before.largest_free_block, ext_after.total_free_bytes,
             ext_after.largest_free_block, ext_after.minimum_free_bytes);
    return false;
}

/* The extra byte detects overflow even for chunked and EOF-delimited replies. */
static size_t read_https(const char *source, const char *url, char *body, size_t limit, int64_t deadline)
{
    int64_t left = deadline - esp_timer_get_time();
    if (left <= 0) return 0;
    esp_http_client_config_t cfg = {
        .url = url, .transport_type = HTTP_TRANSPORT_OVER_SSL, .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true, .timeout_ms = (int)((left + 999) / 1000),
        .buffer_size = 1024, .buffer_size_tx = 512,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return 0;
    size_t used = 0, length = 0;
    if (!open_https(client, source, deadline) || !set_remaining(client, deadline)) goto done;
    int64_t declared = esp_http_client_fetch_headers(client);
    if (declared < 0 || declared > (int64_t)limit || esp_http_client_get_status_code(client) != 200) goto done;
    for (;;) {
        if (!set_remaining(client, deadline)) goto done;
        size_t room = limit + 1 - used;
        int n = esp_http_client_read(client, body + used, room < 512 ? (int)room : 512);
        if (n < 0) goto done;
        if (n == 0) break;
        used += (size_t)n;
        if (used > limit) goto done;
    }
    if (esp_timer_get_time() <= deadline && used && (!declared || used == (size_t)declared) &&
        esp_http_client_is_complete_data_received(client) && !memchr(body, 0, used)) {
        body[used] = '\0';
        length = used;
    }
done:
    esp_http_client_cleanup(client);
    return length;
}

static bool fetch_candidates(lookup_source_t source, const lookup_query_t *query, int64_t deadline,
                             dash_search_result_t *out)
{
    int64_t now = esp_timer_get_time();
    if (now >= deadline) return false;
    int64_t attempt = now + SEARCH_ATTEMPT_MS * 1000;
    if (attempt > deadline) attempt = deadline;
    size_t limit = source == LOOKUP_EASTMONEY ? LOOKUP_EASTMONEY_BYTES : LOOKUP_TENCENT_BYTES;
    char *body = malloc(limit + 1);
    if (!body) return false;
    char url[LOOKUP_URL_BYTES];
    lookup_build_url(source, query, url);
    size_t length = read_https(source == LOOKUP_EASTMONEY ? "eastmoney" : "tencent", url, body, limit, attempt);
    bool ok = length && lookup_parse_candidates(source, body, length, query, out);
    free(body);
    return ok;
}

/* ESP-IDF DNS and header reads can outlive a socket timeout. Keep a single worker
 * slot, including after the HTTP caller's deadline. The last of caller/worker
 * releases the semaphore. A late reply never writes into a caller's output. */
static struct {
    atomic_uint users;
    SemaphoreHandle_t done;
    lookup_query_t query;
    int64_t deadline;
    dash_search_result_t result;
    dash_search_status_t status;
} job;

static void release_job(void)
{
    SemaphoreHandle_t done = job.done;
    if (atomic_fetch_sub(&job.users, 1) == 1) vSemaphoreDelete(done);
}

static void search_worker(void *unused)
{
    (void)unused;
    bool pinyin = job.query.pinyin;
    lookup_source_t first = pinyin ? LOOKUP_TENCENT : LOOKUP_EASTMONEY;
    bool valid = fetch_candidates(first, &job.query, job.deadline, &job.result);
    if (!valid || (pinyin && !job.result.count)) {
        lookup_source_t second = pinyin ? LOOKUP_EASTMONEY : LOOKUP_TENCENT;
        bool other = fetch_candidates(second, &job.query, job.deadline, &job.result);
        /* A secondary hit is conclusive. A miss with a failed source is incomplete. */
        valid = other && (job.result.count || valid);
    }
    job.status = valid ? DASH_SEARCH_OK : DASH_SEARCH_UNAVAILABLE;
    xSemaphoreGive(job.done);
    release_job();
    vTaskDelete(NULL);
}

static dash_search_status_t live_search(const lookup_query_t *query, dash_search_result_t *out)
{
    unsigned idle = 0;
    if (!atomic_compare_exchange_strong(&job.users, &idle, 2)) return DASH_SEARCH_UNAVAILABLE;
    job.query = *query;
    job.result.count = 0;
    job.deadline = esp_timer_get_time() + SEARCH_TOTAL_MS * 1000;
    job.done = xSemaphoreCreateBinary();
    if (!job.done || xTaskCreate(search_worker, "dash_search", 8192, NULL, 4, NULL) != pdPASS) {
        if (job.done) vSemaphoreDelete(job.done);
        atomic_store(&job.users, 0);
        return DASH_SEARCH_UNAVAILABLE;
    }
    dash_search_status_t status = DASH_SEARCH_UNAVAILABLE;
    int64_t left = job.deadline - esp_timer_get_time();
    if (left > 0 && xSemaphoreTake(job.done, pdMS_TO_TICKS((left + 999) / 1000)) == pdTRUE) {
        status = job.status;
        if (status == DASH_SEARCH_OK) {
            out->count = job.result.count;
            memcpy(out->items, job.result.items, out->count * sizeof(out->items[0]));
        }
    }
    release_job();
    return status;
}

dash_search_status_t dash_lookup_search(const char *text, bool online, dash_search_result_t *out)
{
    if (!out) return DASH_SEARCH_INVALID;
    out->count = 0;
    lookup_query_t query;
    if (!lookup_prepare_query(text, &query)) return DASH_SEARCH_INVALID;
    dash_search_status_t status = online ? live_search(&query, out) : DASH_SEARCH_UNAVAILABLE;
    if (status == DASH_SEARCH_OK && (out->count || !query.pinyin)) return status;
    lookup_local_candidates(&query, out);
    return out->count ? DASH_SEARCH_LOCAL : status;
}

/* Only the paired phone's explicit code preview uses this independent quote request. */
bool dash_lookup(const char *symbol, char name_hex[129], double *price, time_t *asof)
{
    if (!name_hex || !price || !asof) return false;
    name_hex[0] = 0;
    *price = NAN;
    *asof = 0;
    if (!symbol || strnlen(symbol, 9) != 8 || !market_symbol_valid(symbol)) return false;
    char url[64];
    snprintf(url, sizeof(url), "https://qt.gtimg.cn/q=%s", symbol);
    enum { LIMIT = 2048 };
    char *body = malloc(LIMIT + 1);
    if (!body) return false;
    bool ok = false;
    size_t used = read_https("tencent-quote", url, body, LIMIT, esp_timer_get_time() + 4000000);
    if (!used) goto done;
    while (used && (body[used - 1] == '\n' || body[used - 1] == '\r')) --used;
    body[used] = 0;
    char *first = strchr(body, '~');
    char *last = first ? strchr(first + 1, '~') : NULL;
    if (!last || last == first + 1 || last - first > 65) goto done;
    char encoded[129];
    size_t i = 0;
    static const char hex[] = "0123456789abcdef";
    for (const char *p = first + 1; p < last; ++p) {
        unsigned char byte = (unsigned char)*p;
        encoded[i++] = hex[byte >> 4];
        encoded[i++] = hex[byte & 15];
    }
    encoded[i] = 0;
    security_t security = {.kind = ASSET_STOCK}; /* Only the price/time fields are used. */
    strcpy(security.symbol, symbol);
    quote_t quote;
    if (market_quote_parse(body, false, &security, time(NULL), &quote)) {
        memcpy(name_hex, encoded, i + 1);
        *price = quote.price;
        *asof = quote.asof;
        ok = true;
    }
done:
    free(body);
    return ok;
}
