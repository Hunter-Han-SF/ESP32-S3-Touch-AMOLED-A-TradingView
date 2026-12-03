#include "dashboard.h"
#include "refresh.h"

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
static dash_config_t staging; /* writer lock protects the flash transaction buffers */
static dash_portfolio_t portfolio = {.revision = 1};
static dash_portfolio_t pf_staging;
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
        !dash_refresh_valid(c->refresh_sec)) return false;
    for (size_t i = 0; i < 4; ++i) {
        if ((unsigned)c->edge_page[i] > PAGE_PORTFOLIO) return false;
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

static bool valid_portfolio(const dash_portfolio_t *p)
{
    if (p->count > DASH_POS_MAX || p->cash_cent < 0 || p->cash_cent > DASH_CASH_MAX) return false;
    for (size_t i = 0; i < p->count; ++i) {
        const position_t *it = &p->items[i];
        const security_t *s = &it->security;
        if (!valid_symbol(s->symbol) ||
            (s->kind != ASSET_STOCK && s->kind != ASSET_ETF && s->kind != ASSET_BOND) ||
            !s->name[0] || !memchr(s->name, 0, sizeof(s->name)) ||
            it->shares < 1 || it->shares > DASH_SHARES_MAX ||
            it->cost_milli < DASH_COST_MIN || it->cost_milli > DASH_COST_MAX ||
            it->updated_at < 0) return false;
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(s->symbol, p->items[j].security.symbol) == 0) return false;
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
    for (size_t i = 0; i < portfolio.count; ++i) {
        if (!strcmp(portfolio.items[i].security.symbol, symbol)) return true;
    }
    return false;
}

static void prune_untracked_locked(void)
{
    for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
        if (quotes[i].symbol[0] && !tracked(quotes[i].symbol)) {
            memset(&quotes[i], 0, sizeof(quotes[i]));
            ++generation;
        }
    }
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
    if (load_blob(nvs, "pos_v1", &pf_staging, sizeof(pf_staging)) && valid_portfolio(&pf_staging)) portfolio = pf_staging;
    size_t qlen = 0;
    if (nvs_get_blob(nvs, "quotes_v1", NULL, &qlen) == ESP_OK && qlen > 0 && qlen <= sizeof(quotes) &&
        (qlen % sizeof(quote_t)) == 0 && nvs_get_blob(nvs, "quotes_v1", quotes, &qlen) == ESP_OK) {
        if (qlen < sizeof(quotes)) ++generation; /* Migrate legacy 23-slot snapshot on checkpoint. */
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
        prune_untracked_locked();
        xSemaphoreGive(mutex);
    }
    xSemaphoreGive(writer);
    return err;
}

esp_err_t dash_config_save(const dash_config_t *cfg)
{
    return dash_config_replace(NULL, cfg);
}

void dash_portfolio_get(dash_portfolio_t *out)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    *out = portfolio;
    xSemaphoreGive(mutex);
}

esp_err_t dash_portfolio_replace(const dash_portfolio_t *expected, const dash_portfolio_t *pf)
{
    if (!pf || !valid_portfolio(pf)) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(writer, portMAX_DELAY);
    if (expected && expected->revision != portfolio.revision) {
        xSemaphoreGive(writer);
        return ESP_ERR_INVALID_STATE;
    }
    pf_staging = *pf;
    pf_staging.revision = portfolio.revision + 1;
    esp_err_t err = save_blob("pos_v1", &pf_staging, sizeof(pf_staging));
    if (err == ESP_OK) {
        xSemaphoreTake(mutex, portMAX_DELAY);
        portfolio = pf_staging;
        prune_untracked_locked();
        xSemaphoreGive(mutex);
    }
    xSemaphoreGive(writer);
    return err;
}

esp_err_t dash_portfolio_save(const dash_portfolio_t *pf)
{
    return dash_portfolio_replace(NULL, pf);
}

uint64_t dash_quotes_generation(void)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    uint64_t v = generation;
    xSemaphoreGive(mutex);
    return v;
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
