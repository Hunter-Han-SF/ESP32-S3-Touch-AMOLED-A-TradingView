#include "dashboard.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

const security_t dash_indices[3] = {
    {"sh000001", "上证指数", ASSET_INDEX},
    {"sz399001", "深证成指", ASSET_INDEX},
    {"sz399006", "创业板指", ASSET_INDEX},
};

static dash_config_t config = {
    .revision = 1, .edge = EDGE_TOP, .mode = MODE_FIXED,
    .edge_page = {PAGE_CLOCK, PAGE_MARKET, PAGE_WATCH, PAGE_MARKET},
    .refresh_sec = 5, .sleep_sec = 120, .brightness = 65,
};
static dash_config_t staging; /* writer lock protects the flash transaction buffer */
static quote_t quotes[DASH_QUOTES_MAX];
static uint64_t generation, stored_generation;
static SemaphoreHandle_t mutex, writer;
static const char *TAG = "store";

static bool valid_symbol(const char *s)
{
    if (strnlen(s, 10) != 8 || s[0] != 's' || (s[1] != 'h' && s[1] != 'z')) return false;
    for (size_t i = 2; i < 8; ++i) if (!isdigit((unsigned char)s[i])) return false;
    return true;
}

static bool valid_config(const dash_config_t *c)
{
    if (c->count > DASH_WATCH_MAX || (unsigned)c->mode > MODE_EDGE_PAGES ||
        (unsigned)c->edge > EDGE_BOTTOM || (unsigned)c->source_mode > SOURCE_SINA ||
        c->brightness < 1 || c->brightness > 100 || c->sleep_sec > 3600 ||
        (c->refresh_sec != 5 && c->refresh_sec != 10 && c->refresh_sec != 30)) return false;
    for (size_t i = 0; i < 4; ++i) {
        if ((unsigned)c->edge_page[i] > PAGE_WATCH) return false;
    }
    for (size_t i = 0; i < c->count; ++i) {
        const security_t *s = &c->watch[i];
        if (!valid_symbol(s->symbol) || (unsigned)s->kind > ASSET_BOND ||
            !s->name[0] || !memchr(s->name, 0, sizeof(s->name))) return false;
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(s->symbol, c->watch[j].symbol) == 0) return false;
        }
    }
    return true;
}

static bool tracked(const char *symbol)
{
    for (size_t i = 0; i < 3; ++i) if (!strcmp(dash_indices[i].symbol, symbol)) return true;
    for (size_t i = 0; i < config.count; ++i) {
        if (!strcmp(config.watch[i].symbol, symbol)) return true;
    }
    return false;
}

static esp_err_t save_blob(const char *key, const void *data, size_t size)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("dashboard", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, key, data, size);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

static bool load_blob(nvs_handle_t nvs, const char *key, void *buffer, size_t len)
{
    size_t actual = 0;
    return nvs_get_blob(nvs, key, NULL, &actual) == ESP_OK && actual == len &&
           nvs_get_blob(nvs, key, buffer, &actual) == ESP_OK;
}

esp_err_t dash_store_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    mutex = xSemaphoreCreateMutex();
    writer = xSemaphoreCreateMutex();
    if (!mutex || !writer) return ESP_ERR_NO_MEM;
    nvs_handle_t nvs;
    err = nvs_open("dashboard", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    if (load_blob(nvs, "cfg_v1", &staging, sizeof(staging)) && valid_config(&staging)) config = staging;
    if (load_blob(nvs, "quotes_v1", quotes, sizeof(quotes))) {
        for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
            quote_t *q = &quotes[i];
            if (!valid_symbol(q->symbol) || !tracked(q->symbol) || q->asof <= 0 ||
                !memchr(q->source, 0, sizeof(q->source)) || !isfinite(q->price) || q->price <= 0) {
                if (q->symbol[0]) ++generation;
                memset(q, 0, sizeof(*q));
            }
        }
    }
    nvs_close(nvs);
    if (generation) dash_quotes_checkpoint();
    return ESP_OK;
}

void dash_config_get(dash_config_t *out)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    *out = config;
    xSemaphoreGive(mutex);
}

esp_err_t dash_config_replace(const dash_config_t *expected, const dash_config_t *cfg)
{
    if (!cfg || !valid_config(cfg)) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(writer, portMAX_DELAY);
    if (expected && expected->revision != config.revision) {
        xSemaphoreGive(writer);
        return ESP_ERR_INVALID_STATE;
    }
    staging = *cfg;
    staging.revision = config.revision + 1;
    esp_err_t err = save_blob("cfg_v1", &staging, sizeof(staging));
    if (err == ESP_OK) {
        xSemaphoreTake(mutex, portMAX_DELAY);
        config = staging;
        for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
            if (quotes[i].symbol[0] && !tracked(quotes[i].symbol)) {
                memset(&quotes[i], 0, sizeof(quotes[i]));
                ++generation;
            }
        }
        xSemaphoreGive(mutex);
    }
    xSemaphoreGive(writer);
    return err;
}

esp_err_t dash_config_save(const dash_config_t *cfg)
{
    return dash_config_replace(NULL, cfg);
}

bool dash_quote_get(const char *symbol, quote_t *out)
{
    bool found = false;
    if (!symbol || !out) return false;
    xSemaphoreTake(mutex, portMAX_DELAY);
    for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
        if (quotes[i].symbol[0] && !strcmp(quotes[i].symbol, symbol)) {
            *out = quotes[i];
            found = true;
            break;
        }
    }
    xSemaphoreGive(mutex);
    return found;
}

void dash_quote_put(const quote_t *quote)
{
    if (!quote || !valid_symbol(quote->symbol) || quote->asof <= 0 ||
        !isfinite(quote->price) || quote->price <= 0) return;
    xSemaphoreTake(mutex, portMAX_DELAY);
    quote_t *slot = NULL;
    if (tracked(quote->symbol)) {
        for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
            if (!quotes[i].symbol[0] && !slot) slot = &quotes[i];
            if (!strcmp(quotes[i].symbol, quote->symbol)) {
                slot = &quotes[i];
                break;
            }
        }
        if (slot && (!slot->symbol[0] || slot->asof <= quote->asof)) {
            *slot = *quote;
            ++generation;
        }
    }
    xSemaphoreGive(mutex);
}

void dash_quotes_checkpoint(void)
{
    /* Serialize NVS operations, but keep the UI's read lock out of flash I/O. */
    xSemaphoreTake(writer, portMAX_DELAY);
    xSemaphoreTake(mutex, portMAX_DELAY);
    uint64_t version = generation;
    quote_t *snapshot = NULL;
    if (version != stored_generation) {
        snapshot = malloc(sizeof(quotes));
        if (snapshot) memcpy(snapshot, quotes, sizeof(quotes));
    }
    xSemaphoreGive(mutex);
    if (snapshot) {
        esp_err_t err = save_blob("quotes_v1", snapshot, sizeof(quotes));
        free(snapshot);
        if (err == ESP_OK) stored_generation = version;
        else ESP_LOGW(TAG, "Snapshot save failed: %s", esp_err_to_name(err));
    }
    xSemaphoreGive(writer);
}
