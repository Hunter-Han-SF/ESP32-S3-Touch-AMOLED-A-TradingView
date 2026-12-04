#include "dashboard.h"
#include "refresh.h"
#include "portfolio_summary.h"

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

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

/* Lengths on the deployed little-endian ESP32-S3. The two pos_v1 writers
 * ended at col_mode and at the old struct's trailing padding respectively. */
enum { OLD_LIST = 20, OLD_CFG = 1644, OLD_POS_MODES = 2107, OLD_POS_PADDED = 2112,
       OLD_QUOTES_WATCH = 23, OLD_QUOTES_UNION = 43 };
/* The persisted config ends after source_mode. Its three former padding bytes
 * after count now hold the format tag, power-save mode and a check byte. */
#define CFG_SIZE offsetof(dash_config_t, power_save)
#define CFG_TAIL (CFG_SIZE - offsetof(dash_config_t, count))
#define CFG_PREF (offsetof(dash_config_t, count) + 1)
enum { CFG_PREF_TAG = 'P', CFG_PREF_CHECK = 0xa1 };
#define PF_TAIL (offsetof(dash_portfolio_t, col_mode) + 1 - offsetof(dash_portfolio_t, count))
_Static_assert(sizeof(security_t) == 80 && sizeof(position_t) == 104 &&
               offsetof(dash_config_t, watch) == 4 && CFG_SIZE == 4 + DASH_WATCH_MAX * 80 + 40 &&
               offsetof(dash_config_t, edge) == CFG_PREF + 3 && CFG_TAIL == 40 &&
               PF_TAIL == 19 && sizeof(quote_t) == 256 &&
               offsetof(quote_t, price) == 40 && sizeof(time_t) == 8, "v1 storage ABI");

/* The active flash transaction and market cache live in PSRAM. Whole native
 * quote records keep both 64-bit timestamps and all 27 doubles verbatim. */
#define PF_SIZE (offsetof(dash_portfolio_t, col_mode) + 1)
typedef union {
    dash_portfolio_t pf;
    uint8_t bytes[1 + DASH_QUOTES_MAX * sizeof(quote_t)];
} store_io_t;
static struct store_state {
    dash_config_t config;
    dash_portfolio_t portfolio;
    quote_t quotes[DASH_QUOTES_MAX];
    store_io_t io; /* writer lock owns this buffer through nvs_commit */
} *store;
static uint64_t generation, price_generation, stored_generation, valuation_generation;
static bool pending_prune;
static SemaphoreHandle_t mutex, writer;
static const char *TAG = "store";

static bool valid_symbol(const char *s)
{
    if (s[0] != 's' || (s[1] != 'h' && s[1] != 'z') || s[8] != '\0') return false;
    for (size_t i = 2; i < 8; ++i) if (s[i] < '0' || s[i] > '9') return false;
    return true;
}

/* NVS supplies object bytes. Check the stored representation before using a bool. */
static bool valid_flag(const bool *flag)
{
    return *(const unsigned char *)flag <= 1;
}

static bool valid_config(const dash_config_t *c)
{
    if (c->count > DASH_WATCH_MAX || (unsigned)c->mode > MODE_EDGE_PAGES ||
        (unsigned)c->edge > EDGE_BOTTOM || (unsigned)c->source_mode > SOURCE_SINA ||
        (unsigned)c->power_save > POWER_SAVE_OFF || c->brightness < 1 || c->brightness > 100 ||
        c->sleep_sec > 3600 || !dash_refresh_valid(c->refresh_sec) || !valid_flag(&c->green_up) ||
        !valid_flag(&c->sort_by_change) || !valid_flag(&c->dim_clock)) return false;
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

static bool index_symbol(const char *symbol)
{
    return strncmp(symbol, "sh000", 5) == 0 || strncmp(symbol, "sz399", 5) == 0;
}

static bool valid_position_kind(const security_t *s)
{
    /* Manual entries can use newly issued codes, but these ranges identify indices
     * even when their user-supplied label claims a tradable asset kind. */
    return (s->kind == ASSET_STOCK || s->kind == ASSET_ETF || s->kind == ASSET_BOND) && !index_symbol(s->symbol);
}

static bool valid_portfolio(const dash_portfolio_t *p)
{
    if (p->count > DASH_POS_MAX || p->cash_cent < 0 || p->cash_cent > DASH_CASH_MAX ||
        !valid_flag(&p->privacy_mask) || p->sort_mode > 3 || p->col_mode > 2) return false;
    for (size_t i = 0; i < p->count; ++i) {
        const position_t *it = &p->items[i];
        const security_t *s = &it->security;
        if (!valid_symbol(s->symbol) || !valid_position_kind(s) ||
            !s->name[0] || !memchr(s->name, 0, sizeof(s->name)) ||
            it->shares < 1 || it->shares > DASH_SHARES_MAX ||
            it->cost_milli < DASH_COST_MIN || it->cost_milli > DASH_COST_MAX ||
            it->updated_at < 0 || it->updated_at > 4102444800LL) return false;
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(s->symbol, p->items[j].security.symbol) == 0) return false;
        }
    }
    return true;
}

static bool tracked(const char *symbol)
{
    for (size_t i = 0; i < 3; ++i) if (!strcmp(dash_indices[i].symbol, symbol)) return true;
    for (size_t i = 0; i < store->config.count; ++i) {
        if (!strcmp(store->config.watch[i].symbol, symbol)) return true;
    }
    for (size_t i = 0; i < store->portfolio.count; ++i) {
        if (!strcmp(store->portfolio.items[i].security.symbol, symbol)) return true;
    }
    return false;
}

static bool valid_quote(const quote_t *q)
{
    return valid_symbol(q->symbol) && memchr(q->source, 0, sizeof(q->source)) &&
           q->asof > 0 && isfinite(q->price) && q->price > 0;
}

static void drop_quote(quote_t *q)
{
    if (valid_quote(q)) { ++price_generation; ++valuation_generation; }
    memset(q, 0, sizeof(*q));
    ++generation;
    pending_prune = true;
}

static void prune_untracked_locked(void)
{
    for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
        quote_t *q = &store->quotes[i];
        if (q->symbol[0] && !tracked(q->symbol)) drop_quote(q);
    }
}

enum store_key { CFG, POS, QUOTES, KEY_COUNT };
static const char *const banks[KEY_COUNT][2] = {
    {"cfg_v1", "cfg_b"}, {"pos_v1", "pos_b"}, {"quotes_v1", "quotes_b"}
};
static uint8_t selected_banks, cleanup_mask;
static bool selector_needs_remount;

static unsigned active_bank(enum store_key key) { return (selected_banks >> key) & 1u; }

/* In IDF 5.5.3 writeMultiPageBlob moves to another page before the first
 * chunk if tailroom < payload and tailroom < 4000/10. Thus every <=384-byte
 * payload has exactly one BLOB_DATA. No two chunks ever share the same key.
 * Distinct names for the two banks also prevent old/new chunk collisions. */
enum { PART_BYTES = 384 };
static const size_t max_bytes[KEY_COUNT] = {CFG_SIZE, PF_SIZE, sizeof(((store_io_t *)0)->bytes)};

static void part_key(char name[6], enum store_key key, unsigned bank, size_t part)
{
    name[0] = "cpq"[key];
    name[1] = bank ? 'b' : 'a';
    name[2] = (char)('0' + part / 10);
    name[3] = (char)('0' + part % 10);
    name[4] = 0;
}
_Static_assert(sizeof(((store_io_t *)0)->bytes) <= 100 * PART_BYTES, "two-digit part numbers");

static esp_err_t erase_bank(nvs_handle_t h, enum store_key key, unsigned bank)
{
    bool changed = false;
    size_t parts = (max_bytes[key] + PART_BYTES - 1) / PART_BYTES;
    /* Descending removal preserves a contiguous prefix after an interrupted
     * erase. Scanning all possible parts also handles an uncommitted write. */
    while (parts) {
        char name[6];
        part_key(name, key, bank, --parts);
        esp_err_t err = nvs_erase_key(h, name);
        if (err == ESP_OK) changed = true;
        else if (err != ESP_ERR_NVS_NOT_FOUND) return err;
    }
    esp_err_t err = nvs_erase_key(h, banks[key][bank]);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    return changed || err == ESP_OK ? nvs_commit(h) : ESP_OK;
}

/* Reclaim interrupted writes or superseded copies. Never erase a selected bank. */
static esp_err_t cleanup(nvs_handle_t h)
{
    for (int i = 0; i < KEY_COUNT; ++i) {
        uint8_t bit = (uint8_t)(1u << i);
        if (!(cleanup_mask & bit)) continue;
        enum store_key key = (enum store_key)i;
        esp_err_t err = erase_bank(h, key, !active_bank(key));
        if (err != ESP_OK) return err;
        cleanup_mask &= (uint8_t)~bit;
    }
    return ESP_OK;
}

/* The four-byte length record distinguishes a segmented bank from deployed
 * raw blobs. Publish the bank only after all of its parts are durable. */
static esp_err_t write_bank(nvs_handle_t h, enum store_key key, unsigned bank, const uint8_t *data, size_t size)
{
    for (size_t off = 0; off < size; off += PART_BYTES) {
        char name[6];
        part_key(name, key, bank, off / PART_BYTES);
        size_t n = size - off < PART_BYTES ? size - off : PART_BYTES;
        esp_err_t err = nvs_set_blob(h, name, data + off, n);
        if (err != ESP_OK) return err;
    }
    uint8_t header[4] = {'D', '2', (uint8_t)size, (uint8_t)(size >> 8)};
    return nvs_set_blob(h, banks[key][bank], header, sizeof(header));
}

static esp_err_t save_blob(enum store_key key, const void *data, size_t size)
{
    if (selector_needs_remount) return ESP_ERR_NVS_REMOVE_FAILED;
    nvs_handle_t h;
    esp_err_t err = nvs_open("dashboard", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    uint8_t bit = (uint8_t)(1u << key);
    err = cleanup(h);
    if (err == ESP_OK) {
        cleanup_mask |= bit;
        err = write_bank(h, key, !active_bank(key), data, size);
    }
    if (err == ESP_OK) err = nvs_commit(h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, "banks", selected_banks ^ bit);
        /* IDF documents REMOVE_FAILED as a written selector whose old entry
         * cannot be retired until NVS reinitializes. Preserve BOTH banks. */
        if (err == ESP_ERR_NVS_REMOVE_FAILED) selector_needs_remount = true;
        if (err == ESP_OK) err = nvs_commit(h);
    }
    if (err == ESP_OK) {
        selected_banks ^= bit;
        /* The published transaction succeeded. Retry a failed erase before the
         * next write, including writes to another logical key. */
        (void)cleanup(h);
    }
    nvs_close(h);
    return err;
}

static size_t encode_quotes(void)
{
    uint8_t *bytes = store->io.bytes;
    unsigned count = 0;
    for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
        if (!store->quotes[i].symbol[0]) continue;
        memcpy(bytes + 1 + count * sizeof(quote_t), &store->quotes[i], sizeof(quote_t));
        ++count;
    }
    bytes[0] = (uint8_t)count;
    return 1 + count * sizeof(quote_t);
}

/* Caller holds writer. Readers and quote puts stay live during flash I/O. */
static esp_err_t checkpoint_locked(void)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    uint64_t version = generation;
    if (version == stored_generation) {
        xSemaphoreGive(mutex);
        return ESP_OK;
    }
    size_t size = encode_quotes();
    xSemaphoreGive(mutex);
    esp_err_t err = save_blob(QUOTES, store->io.bytes, size);
    if (err == ESP_OK) {
        stored_generation = version;
        pending_prune = false;
    }
    return err;
}

/* A remove followed by re-add can beat the market worker's checkpoint. Make
 * previous removals durable before a newly tracked symbol can match stale flash. */
static esp_err_t checkpoint_before_add(const dash_config_t *cfg, const dash_portfolio_t *pf)
{
    if (pending_prune) {
        for (size_t i = 0; i < cfg->count; ++i) {
            if (!tracked(cfg->watch[i].symbol)) return checkpoint_locked();
        }
        for (size_t i = 0; i < pf->count; ++i) {
            if (!tracked(pf->items[i].security.symbol)) return checkpoint_locked();
        }
    }
    return ESP_OK;
}

/* Ignore missing or malformed values. An I/O error must not turn a temporarily
 * unreadable watchlist or portfolio into a destructive prune. */
static esp_err_t read_blob(nvs_handle_t nvs, const char *key, void *data, size_t *len)
{
    esp_err_t err = nvs_get_blob(nvs, key, data, len);
    if (err == ESP_ERR_NVS_NOT_FOUND || err == ESP_ERR_NVS_INVALID_LENGTH || err == ESP_ERR_NVS_TYPE_MISMATCH) {
        *len = 0;
        return ESP_OK;
    }
    return err;
}

static esp_err_t read_bank(nvs_handle_t h, enum store_key key, size_t *len, bool *segmented)
{
    if (segmented) *segmented = false;
    size_t limit = *len;
    unsigned bank = active_bank(key);
    uint8_t *bytes = store->io.bytes;
    esp_err_t err = read_blob(h, banks[key][bank], bytes, len);
    if (err != ESP_OK || *len != 4) return err; /* legacy blob or missing key */
    size_t size = (size_t)bytes[2] | (size_t)bytes[3] << 8;
    *len = 0;
    if (bytes[0] != 'D' || bytes[1] != '2' || !size || size > limit) return ESP_OK;
    for (size_t off = 0; off < size; off += PART_BYTES) {
        char name[6];
        part_key(name, key, bank, off / PART_BYTES);
        size_t n = size - off < PART_BYTES ? size - off : PART_BYTES;
        size_t got = n;
        err = read_blob(h, name, bytes + off, &got);
        if (err != ESP_OK || got != n) return err;
    }
    *len = size;
    if (segmented) *segmented = true;
    return ESP_OK;
}

static bool decode_config(size_t len, bool segmented)
{
    dash_config_t *cfg = &store->config;
    const uint8_t *raw = store->io.bytes;
    cfg->power_save = POWER_SAVE_AUTO;
    if (len == CFG_SIZE) {
        memcpy(cfg, raw, CFG_SIZE);
        const uint8_t *pref = raw + CFG_PREF;
        /* All tagged writes are segmented. Raw config blobs can have arbitrary padding. */
        if (segmented && pref[0] == CFG_PREF_TAG && pref[1] <= POWER_SAVE_OFF && pref[2] == (CFG_PREF_CHECK ^ pref[1]))
            cfg->power_save = (power_save_mode_t)pref[1];
    } else if (len == OLD_CFG) {
        /* A 20-entry writer never stored a preference, even if its padding matches the tag. */
        if (raw[1604] > OLD_LIST) return false;
        memcpy(&cfg->revision, raw, 4);
        memcpy(cfg->watch, raw + 4, OLD_LIST * sizeof(security_t));
        memcpy((uint8_t *)cfg + offsetof(dash_config_t, count), raw + 1604, CFG_TAIL);
    } else return false;
    return valid_config(cfg);
}

static bool decode_portfolio(size_t len)
{
    dash_portfolio_t *pf = &store->portfolio;
    if (len == PF_SIZE) {
        memcpy(pf, &store->io.pf, PF_SIZE);
    } else if (len == OLD_POS_MODES || len == OLD_POS_PADDED) {
        const uint8_t *raw = store->io.bytes;
        if (raw[2088] > OLD_LIST) return false;
        memcpy(&pf->revision, raw, 4);
        memcpy(pf->items, raw + 8, OLD_LIST * sizeof(position_t));
        /* The two preference bytes were padding in the 2112-byte writer. */
        memcpy((uint8_t *)pf + offsetof(dash_portfolio_t, count), raw + 2088,
               len == OLD_POS_MODES ? PF_TAIL : PF_TAIL - 2);
        /* Older manual-entry validation could store index codes as positions. */
        size_t kept = 0;
        for (size_t i = 0; i < pf->count; ++i) {
            const char *symbol = pf->items[i].security.symbol;
            if (valid_symbol(symbol) && index_symbol(symbol)) continue;
            if (kept != i) pf->items[kept] = pf->items[i];
            ++kept;
        }
        memset(pf->items + kept, 0, (pf->count - kept) * sizeof(pf->items[0]));
        pf->count = (uint8_t)kept;
    } else return false;
    return valid_portfolio(pf);
}

static void decode_quotes(size_t len)
{
    size_t count;
    if (len == OLD_QUOTES_WATCH * sizeof(quote_t) || len == OLD_QUOTES_UNION * sizeof(quote_t)) {
        memcpy(store->quotes, store->io.bytes, len);
        count = len / sizeof(quote_t);
        ++generation; /* Failed migration leaves the old blob durable and retryable. */
    } else {
        if (!len) return;
        count = store->io.bytes[0];
        if (count > DASH_QUOTES_MAX || len != 1 + count * sizeof(quote_t)) return;
        memcpy(store->quotes, store->io.bytes + 1, len - 1);
    }
    /* Both lists have already been restored. Keep a shared symbol until its
     * final reference disappears, even when the old checkpoint predates the edit. */
    for (size_t i = 0; i < count; ++i) {
        quote_t *q = &store->quotes[i];
        if (q->symbol[0] && (!valid_quote(q) || !tracked(q->symbol))) drop_quote(q);
    }
}

static esp_err_t restore(nvs_handle_t nvs)
{
    esp_err_t err = nvs_get_u8(nvs, "banks", &selected_banks);
    if (err == ESP_ERR_NVS_NOT_FOUND) selected_banks = 0; /* pre-bank firmware */
    else if (err != ESP_OK) return err;
    if (selected_banks >= (1u << KEY_COUNT)) return ESP_ERR_INVALID_STATE;
    size_t len = CFG_SIZE;
    bool segmented;
    err = read_bank(nvs, CFG, &len, &segmented);
    if (err != ESP_OK) return err;
    if (!decode_config(len, segmented)) {
        dash_config_t *cfg = &store->config;
        memset(cfg, 0, sizeof(*cfg));
        cfg->revision = 1;
        cfg->edge_page[EDGE_LEFT] = cfg->edge_page[EDGE_BOTTOM] = PAGE_MARKET;
        cfg->edge_page[EDGE_RIGHT] = PAGE_WATCH;
        cfg->refresh_sec = 5;
        cfg->sleep_sec = 120;
        cfg->brightness = 65;
        cfg->power_save = POWER_SAVE_AUTO;
    }
    len = sizeof(store->io.pf);
    err = read_bank(nvs, POS, &len, NULL);
    if (err != ESP_OK) return err;
    if (!decode_portfolio(len)) {
        memset(&store->portfolio, 0, sizeof(store->portfolio));
        store->portfolio.revision = 1;
    }
    len = sizeof(store->io.bytes);
    err = read_bank(nvs, QUOTES, &len, NULL);
    if (err == ESP_OK) {
        decode_quotes(len);
        cleanup_mask = (1u << KEY_COUNT) - 1;
        (void)cleanup(nvs);
    }
    return err;
}

esp_err_t dash_store_init(void)
{
    if (store) return ESP_OK;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    nvs_handle_t nvs;
    err = nvs_open("dashboard", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
#ifdef ESP_PLATFORM
    store = heap_caps_calloc(1, sizeof(*store), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    store = calloc(1, sizeof(*store));
#endif
    if (!mutex) mutex = xSemaphoreCreateMutex();
    if (!writer) writer = xSemaphoreCreateMutex();
    err = store && mutex && writer ? restore(nvs) : ESP_ERR_NO_MEM;
    nvs_close(nvs);
    if (err != ESP_OK) {
        free(store);
        store = NULL;
        return err;
    }
    if (generation) dash_quotes_checkpoint();
    return ESP_OK;
}

void dash_config_get(dash_config_t *out)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    *out = store->config;
    xSemaphoreGive(mutex);
}

orientation_mode_t dash_orientation_mode(void)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    orientation_mode_t mode = store->config.mode;
    xSemaphoreGive(mutex);
    return mode;
}

power_save_mode_t dash_power_save_mode(void)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    power_save_mode_t mode = store->config.power_save;
    xSemaphoreGive(mutex);
    return mode;
}

void dash_store_revisions(uint32_t *config_revision, uint32_t *portfolio_revision)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    *config_revision = store->config.revision;
    *portfolio_revision = store->portfolio.revision;
    xSemaphoreGive(mutex);
}

esp_err_t dash_config_replace(const dash_config_t *expected, const dash_config_t *cfg)
{
    if (!cfg || !valid_config(cfg)) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(writer, portMAX_DELAY);
    if (expected && expected->revision != store->config.revision) {
        xSemaphoreGive(writer);
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t revision = store->config.revision + 1;
    esp_err_t err = checkpoint_before_add(cfg, &store->portfolio);
    if (err == ESP_OK) {
        uint8_t *raw = store->io.bytes;
        memcpy(raw, cfg, CFG_SIZE);
        memcpy(raw, &revision, sizeof(revision));
        raw[CFG_PREF] = CFG_PREF_TAG;
        raw[CFG_PREF + 1] = (uint8_t)cfg->power_save;
        raw[CFG_PREF + 2] = CFG_PREF_CHECK ^ raw[CFG_PREF + 1];
        err = save_blob(CFG, raw, CFG_SIZE);
    }
    if (err == ESP_OK) {
        xSemaphoreTake(mutex, portMAX_DELAY);
        store->config = *cfg;
        store->config.revision = revision;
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
    *out = store->portfolio;
    xSemaphoreGive(mutex);
}

esp_err_t dash_portfolio_replace(const dash_portfolio_t *expected, const dash_portfolio_t *pf)
{
    if (!pf || !valid_portfolio(pf)) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(writer, portMAX_DELAY);
    if (expected && expected->revision != store->portfolio.revision) {
        xSemaphoreGive(writer);
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t revision = store->portfolio.revision + 1;
    esp_err_t err = checkpoint_before_add(&store->config, pf);
    if (err == ESP_OK) {
        store->io.pf = *pf;
        store->io.pf.revision = revision;
        err = save_blob(POS, &store->io.pf, PF_SIZE);
    }
    if (err == ESP_OK) {
        xSemaphoreTake(mutex, portMAX_DELAY);
        store->portfolio = *pf;
        store->portfolio.revision = revision;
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

void dash_quote_generations(uint64_t *all_quotes, uint64_t *prices)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    *all_quotes = generation;
    *prices = price_generation;
    xSemaphoreGive(mutex);
}

bool dash_valuation_read(valuation_version_t *version, bool force, valuation_book_t *book)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    const dash_portfolio_t *pf = &store->portfolio;
    bool changed = force || version->portfolio != pf->revision || version->quotes != valuation_generation;
    if (changed) {
        version->portfolio = pf->revision;
        version->quotes = valuation_generation; /* Includes changes to previous close and source time. */
        book->count = pf->count;
        book->cash_cent = pf->cash_cent;
        for (int i = 0; i < pf->count; ++i) {
            const position_t *p = &pf->items[i];
            valuation_row_t *r = &book->rows[i];
            *r = (valuation_row_t){.shares = p->shares, .cost_milli = p->cost_milli, .updated_at = p->updated_at};
            memcpy(r->symbol, p->security.symbol, sizeof(r->symbol));
            for (int j = 0; j < DASH_QUOTES_MAX; ++j) {
                const quote_t *q = &store->quotes[j];
                if (q->symbol[0] && !strcmp(q->symbol, r->symbol)) {
                    r->price = q->price;
                    r->previous = q->previous;
                    r->asof = q->asof;
                    break;
                }
            }
        }
    }
    xSemaphoreGive(mutex);
    return changed;
}

bool dash_quote_get(const char *symbol, quote_t *out)
{
    bool found = false;
    if (!symbol || !out) return false;
    xSemaphoreTake(mutex, portMAX_DELAY);
    for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
        if (store->quotes[i].symbol[0] && !strcmp(store->quotes[i].symbol, symbol)) {
            *out = store->quotes[i];
            found = true;
            break;
        }
    }
    xSemaphoreGive(mutex);
    return found;
}

/* The caller matched the symbol. Ignore unused string bytes and the alignment
 * padding before asof when detecting a repeated, otherwise identical snapshot. */
static bool same_quote(const quote_t *a, const quote_t *b)
{
    size_t from = offsetof(quote_t, asof);
    return !strcmp(a->source, b->source) &&
           !memcmp((const unsigned char *)a + from, (const unsigned char *)b + from, sizeof(*a) - from);
}

void dash_quote_put(const quote_t *quote)
{
    if (!quote || !valid_quote(quote)) return;
    xSemaphoreTake(mutex, portMAX_DELAY);
    quote_t *slot = NULL;
    if (tracked(quote->symbol)) {
        for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
            quote_t *q = &store->quotes[i];
            if (!q->symbol[0] && !slot) slot = q;
            if (!strcmp(q->symbol, quote->symbol)) {
                slot = q;
                break;
            }
        }
        if (slot && (!slot->symbol[0] || (slot->asof <= quote->asof && !same_quote(slot, quote)))) {
            if (!slot->symbol[0] || slot->price != quote->price) ++price_generation;
            if (!slot->symbol[0] || slot->asof != quote->asof || slot->price != quote->price ||
                memcmp(&slot->previous, &quote->previous, sizeof(slot->previous))) ++valuation_generation;
            *slot = *quote;
            ++generation;
        }
    }
    xSemaphoreGive(mutex);
}

void dash_quotes_checkpoint(void)
{
    xSemaphoreTake(writer, portMAX_DELAY);
    esp_err_t err = checkpoint_locked();
    xSemaphoreGive(writer);
    if (err != ESP_OK) ESP_LOGW(TAG, "Snapshot save failed: %s", esp_err_to_name(err));
}
