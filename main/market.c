#include "market_parse.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define CHART_SLOTS 8
#define HTTP_BUDGET_MS 5000
#define SECTOR_INTERVAL_MS 60000
#define NEVER INT64_MAX

static const char sector_url[] = "https://push2.eastmoney.com/api/qt/clist/get?pn=1&pz=9&po=1&np=1&fltt=2&invt=2"
    "&fid=f6&fs=m%3A90%2Bt%3A2%2Bf%3A%2150&fields=f12%2Cf14%2Cf3%2Cf6%2Cf124";
static const char tencent_referer[] = "https://gu.qq.com/";

typedef struct {
    page_t page;
    chart_period_t period;
    security_t selected;
    bool awake, sectors;
    uint32_t version;
} view_t;

typedef struct {
    chart_t data;
    int64_t received_ms;
} chart_slot_t;

typedef struct {
    chart_slot_t cache[CHART_SLOTS];
    union { chart_t chart; sector_snapshot_t sectors; } incoming;
    char body[MARKET_BODY_LIMIT + 1];
    dash_config_t config;
    dash_portfolio_t portfolio;
} market_memory_t;

typedef struct {
    unsigned failures, confirmations;
    bool backup;
    int64_t probe_ms;
} source_state_t;

typedef struct {
    unsigned valid, published;
    time_t oldest;
    bool sina;
} batch_t;

/* Only the worker owns the transport, parser scratch, source selection and deadlines. */
static market_memory_t *memory;
static esp_http_client_handle_t client;
static bool close_after_response;
static int64_t last_http_ms;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t cache_mutex;
static TaskHandle_t worker;
static view_t view = {.page = PAGE_MARKET, .awake = true, .version = 1};
static bool manual, starting, busy;
static uint32_t busy_version;
static const char *status = "等待联网";
/* One RAM-only publication. The worker is the sole writer; getters copy under lock. */
static sector_snapshot_t sector_cache;
static int64_t sector_received_ms = -1;
static time_t sector_oldest;
static bool sector_failed;

static int64_t monotonic_ms(void) { return esp_timer_get_time() / 1000; }

static view_t read_view(void)
{
    portENTER_CRITICAL(&lock);
    view_t copy = view;
    portEXIT_CRITICAL(&lock);
    return copy;
}

static bool sector_live(market_session_t session)
{
    return session == MARKET_OPEN_AUCTION || session == MARKET_MORNING ||
           session == MARKET_AFTERNOON || session == MARKET_CLOSE_AUCTION;
}

sector_state_t dash_sector_get(sector_snapshot_t *out)
{
    time_t wall = time(NULL);
    market_session_t session = market_session(wall, NULL);
    network_status_t net;
    dash_network_status(&net);
    int64_t now = monotonic_ms();
    portENTER_CRITICAL(&lock);
    if (out) *out = sector_cache;
    bool visible = view.awake && view.sectors;
    sector_state_t state;
    if (sector_cache.count) {
        bool fresh = visible && net.online && sector_live(session) && !sector_failed &&
                     now - sector_received_ms <= 2 * SECTOR_INTERVAL_MS &&
                     difftime(wall, sector_oldest) <= 120 && difftime(sector_cache.asof, wall) <= 120;
        state = fresh ? SECTOR_READY : SECTOR_CACHED;
    } else {
        bool loading = visible && busy && busy_version == view.version;
        state = net.online && session != MARKET_NO_TIME && (loading || !sector_failed) ?
                SECTOR_WAITING : SECTOR_UNAVAILABLE;
    }
    portEXIT_CRITICAL(&lock);
    return state;
}

static void set_status(uint32_t version, const char *text)
{
    portENTER_CRITICAL(&lock);
    if (version == view.version && (!view.sectors || !view.awake)) status = text;
    portEXIT_CRITICAL(&lock);
}

const char *dash_data_status(void)
{
    portENTER_CRITICAL(&lock);
    bool updating = busy && busy_version == view.version;
    bool sectors = view.awake && view.sectors;
    const char *text = status;
    portEXIT_CRITICAL(&lock);
    if (updating) return "更新中";
    if (sectors) {
        switch (dash_sector_get(NULL)) {
        case SECTOR_READY: return "东方财富";
        case SECTOR_CACHED: return "上次快照";
        case SECTOR_UNAVAILABLE: return "板块暂缺";
        case SECTOR_WAITING: return "等待更新";
        }
    }
    return text;
}

const char *dash_market_stage(time_t now)
{
    view_t v = read_view();
    return market_session_name(market_session(now, v.page == PAGE_DETAIL ? &v.selected : NULL));
}

void dash_data_view(page_t page, const security_t *selected, chart_period_t period, bool awake, bool sectors)
{
    if ((unsigned)page > PAGE_DETAIL || (unsigned)period > PERIOD_MONTH) return;
    security_t s = {0};
    if (page == PAGE_DETAIL && selected && market_symbol_valid(selected->symbol)) s = *selected;
    if (page != PAGE_DETAIL) period = PERIOD_MINUTE;
    sectors = page == PAGE_MARKET && sectors;
    portENTER_CRITICAL(&lock);
    bool changed = view.page != page || view.period != period || view.awake != awake || view.sectors != sectors ||
                   view.selected.kind != s.kind || strcmp(view.selected.symbol, s.symbol) != 0;
    if (changed) {
        view.page = page;
        view.selected = s;
        view.period = period;
        view.awake = awake;
        view.sectors = sectors;
        manual = false;
        ++view.version;
    }
    TaskHandle_t task = worker;
    portEXIT_CRITICAL(&lock);
    if (changed && task) xTaskNotifyGive(task);
}

void dash_data_refresh(void)
{
    portENTER_CRITICAL(&lock);
    bool request = view.awake && !manual && !(busy && busy_version == view.version);
    if (request) manual = true;
    TaskHandle_t task = worker;
    portEXIT_CRITICAL(&lock);
    if (request && task) xTaskNotifyGive(task);
}

/* The newest validation selects between plain and adjusted histories for the public lookup. */
static int chart_index(const char *symbol, chart_period_t period)
{
    int best = -1;
    for (int i = 0; i < CHART_SLOTS; ++i) {
        const chart_slot_t *slot = &memory->cache[i];
        if (slot->data.count && slot->data.period == period && !strcmp(slot->data.symbol, symbol) &&
            (best < 0 || slot->received_ms > memory->cache[best].received_ms)) best = i;
    }
    return best;
}

bool dash_chart_get(const char *symbol, chart_period_t period, chart_t *out)
{
    if (!symbol || !out || !cache_mutex) return false;
    xSemaphoreTake(cache_mutex, portMAX_DELAY);
    int i = memory ? chart_index(symbol, period) : -1;
    if (i >= 0) {
        const chart_t *c = &memory->cache[i].data;
        memcpy(out, c, offsetof(chart_t, points) + c->count * sizeof(c->points[0]));
    }
    xSemaphoreGive(cache_mutex);
    return i >= 0;
}

static bool publish_chart(int64_t now)
{
    chart_t *c = &memory->incoming.chart;
    xSemaphoreTake(cache_mutex, portMAX_DELAY);
    int current = chart_index(c->symbol, c->period);
    int slot = 0;
    bool valid = true;
    if (current >= 0) {
        const chart_t *old = &memory->cache[current].data;
        int date = strcmp(c->date, old->date);
        int tail = strcmp(c->points[c->count - 1].stamp, old->points[old->count - 1].stamp);
        valid = date > 0 || (date == 0 && tail >= 0);
        /* A single duplicate last row must not displace a complete cached history. */
        if (!date && !tail && old->adjusted == c->adjusted && c->count < old->count) valid = false;
    }
    if (valid) {
        for (int i = 0; i < CHART_SLOTS; ++i) {
            chart_slot_t *e = &memory->cache[i];
            if (e->data.count && e->data.period == c->period && e->data.adjusted == c->adjusted &&
                !strcmp(e->data.symbol, c->symbol)) { slot = i; break; }
            if (e->received_ms < memory->cache[slot].received_ms) slot = i;
        }
        memcpy(&memory->cache[slot].data, c, offsetof(chart_t, points) + c->count * sizeof(c->points[0]));
        memory->cache[slot].received_ms = now;
    }
    xSemaphoreGive(cache_mutex);
    return valid;
}

static void release_client(void)
{
    if (client) esp_http_client_cleanup(client);
    client = NULL;
}

static esp_err_t on_http_event(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(e->header_key, "Connection") &&
        !strcasecmp(e->header_value, "close")) close_after_response = true;
    return ESP_OK;
}

static bool set_remaining_timeout(int64_t deadline, uint32_t sector_version)
{
    if (sector_version) {
        network_status_t net;
        dash_network_status(&net);
        if (!net.online || read_view().version != sector_version) return false;
    }
    int64_t left = deadline - monotonic_ms();
    return left > 0 && esp_http_client_set_timeout_ms(client, (int)left) == ESP_OK;
}

static size_t read_http(const char *url, const char *referer, size_t limit, uint32_t sector_version)
{
    int64_t start = monotonic_ms(), deadline = start + HTTP_BUDGET_MS;
    if (client && start - last_http_ms > 15000) release_client();
    if (!client) {
        esp_http_client_config_t cfg = {.url = url, .crt_bundle_attach = esp_crt_bundle_attach,
            .transport_type = HTTP_TRANSPORT_OVER_SSL, .timeout_ms = HTTP_BUDGET_MS,
            .disable_auto_redirect = true, .buffer_size = 1024, .buffer_size_tx = 768,
            .user_agent = "Mozilla/5.0 (ESP32 Market Dashboard)", .event_handler = on_http_event};
        client = esp_http_client_init(&cfg);
    /* IDF set_url replaces Host and closes the old TLS connection on a host change. */
    } else if (esp_http_client_set_url(client, url) != ESP_OK) goto fail;
    if (!client) return 0;
    /* Both a fixed length and chunked/EOF framing are accepted only after complete reception. */
    close_after_response = false;
    if (esp_http_client_set_header(client, "Referer", referer) != ESP_OK ||
        !set_remaining_timeout(deadline, sector_version) || esp_http_client_open(client, 0) != ESP_OK ||
        !set_remaining_timeout(deadline, sector_version)) goto fail;
    int64_t declared = esp_http_client_fetch_headers(client);
    if (declared < 0 || declared > (int64_t)limit || esp_http_client_get_status_code(client) != 200) goto fail;
    size_t used = 0;
    for (;;) {
        if (!set_remaining_timeout(deadline, sector_version)) goto fail;
        size_t room = limit + 1 - used;
        int n = esp_http_client_read(client, memory->body + used, room < 1024 ? (int)room : 1024);
        if (n < 0) goto fail;
        used += n;
        if (used > limit) goto fail;
        if (!n) break;
    }
    if (monotonic_ms() > deadline || !esp_http_client_is_complete_data_received(client) || !used ||
        (declared > 0 && used != (size_t)declared) || memchr(memory->body, 0, used)) goto fail;
    memory->body[used] = 0;
    last_http_ms = monotonic_ms();
    if (close_after_response) release_client();
    return used;
fail:
    release_client();
    return 0;
}

static size_t subscriptions(const view_t *v, const security_t **list)
{
    size_t count = 0;
    if ((v->page == PAGE_MARKET && !v->sectors) || v->page == PAGE_CLOCK) {
        for (size_t i = 0; i < 3; ++i) list[count++] = &dash_indices[i];
    } else if (v->page == PAGE_WATCH) {
        for (int i = 0; i < memory->config.count && i < DASH_WATCH_MAX; ++i) {
            const security_t *s = &memory->config.watch[i];
            if (market_symbol_valid(s->symbol)) list[count++] = s;
        }
    } else if (v->page == PAGE_PORTFOLIO) {
        for (int i = 0; i < memory->portfolio.count && i < DASH_POS_MAX; ++i) {
            const security_t *s = &memory->portfolio.items[i].security;
            if (market_symbol_valid(s->symbol)) list[count++] = s;
        }
    } else if (v->page == PAGE_DETAIL && market_symbol_valid(v->selected.symbol)) list[count++] = &v->selected;
    return count;
}

static batch_t fetch_quotes(bool sina, const security_t **list, size_t count, bool publish)
{
    _Static_assert(DASH_QUOTES_MAX <= 64, "quote batch mask fits in uint64_t");
    batch_t result = {.sina = sina};
    char url[72 + 9 * DASH_QUOTES_MAX];
    strcpy(url, sina ? "https://hq.sinajs.cn/list=" : "https://qt.gtimg.cn/q=");
    for (size_t i = 0; i < count; ++i) {
        if (i) strcat(url, ",");
        strcat(url, list[i]->symbol);
    }
    if (!count || !read_http(url, sina ? "https://finance.sina.com.cn/" : tencent_referer, MARKET_BODY_LIMIT, 0))
        return result;
    time_t fetched = time(NULL);
    char *cursor = memory->body;
    uint64_t seen = 0;
    for (char *line = strtok_r(cursor, "\r\n", &cursor); line; line = strtok_r(NULL, "\r\n", &cursor)) {
        for (size_t i = 0; i < count; ++i) {
            uint64_t bit = 1ULL << i;
            quote_t q;
            if ((seen & bit) || !market_quote_parse(line, sina, list[i], fetched, &q)) continue;
            seen |= bit;
            ++result.valid;
            if (!result.oldest || q.asof < result.oldest) result.oldest = q.asof;
            quote_t old;
            if (publish && (!dash_quote_get(q.symbol, &old) || old.asof <= q.asof)) {
                dash_quote_put(&q);
                ++result.published;
            }
            break;
        }
    }
    return result;
}

static batch_t update_quotes(source_state_t *src, const security_t **list, size_t n, uint32_t version)
{
    if (memory->config.source_mode != SOURCE_AUTO)
        return fetch_quotes(memory->config.source_mode == SOURCE_SINA, list, n, true);
    if (!src->backup) {
        batch_t primary = fetch_quotes(false, list, n, true);
        if (primary.valid) { src->failures = 0; return primary; }
        if (src->failures < 3) ++src->failures;
        if (src->failures < 3 || read_view().version != version) return primary;
    } else if (monotonic_ms() >= src->probe_ms) {
        bool switch_on_success = src->confirmations != 0;
        batch_t probe = fetch_quotes(false, list, n, switch_on_success);
        src->confirmations = probe.valid ? src->confirmations + 1 : 0;
        src->probe_ms = monotonic_ms() + (probe.valid ? 30000 : 300000);
        if (src->confirmations == 2) { *src = (source_state_t){0}; return probe; }
        if (read_view().version != version) return probe;
    }
    batch_t backup = fetch_quotes(true, list, n, true);
    if (backup.valid && !src->backup) {
        src->backup = true;
        src->probe_ms = monotonic_ms() + 300000;
    }
    return backup;
}

static const security_t *chart_security(const view_t *v)
{
    if (v->page == PAGE_MARKET && !v->sectors) return &dash_indices[0];
    if (v->page == PAGE_DETAIL && market_symbol_valid(v->selected.symbol)) return &v->selected;
    return NULL;
}

static bool fetch_chart(const security_t *s, chart_period_t period)
{
    char url[160];
    if (period == PERIOD_MINUTE) {
        snprintf(url, sizeof(url), "https://web.ifzq.gtimg.cn/appstock/app/minute/query?code=%s", s->symbol);
    } else {
        static const char *const periods[] = {NULL, "day", "week", "month"};
        bool qfq = s->kind == ASSET_STOCK || s->kind == ASSET_ETF;
        snprintf(url, sizeof(url), "https://web.ifzq.gtimg.cn/appstock/app/fqkline/get?param=%s,%s,,,120,%s",
                 s->symbol, periods[period], qfq ? "qfq" : "");
    }
    size_t length = read_http(url, tencent_referer, MARKET_BODY_LIMIT, 0);
    return length && market_chart_parse(memory->body, length, s, period, time(NULL), &memory->incoming.chart) &&
           publish_chart(monotonic_ms());
}

static int quote_interval(market_session_t session, time_t utc)
{
    int normal = memory->config.refresh_sec;
    switch (session) {
    case MARKET_OPEN_AUCTION: case MARKET_WAIT_OPEN: return normal > 10 ? normal : 10;
    case MARKET_MORNING: case MARKET_AFTERNOON: case MARKET_CLOSE_AUCTION: return normal;
    case MARKET_AFTER_HOURS: return 30;
    case MARKET_UNKNOWN_YEAR: {
        int weekday = ((utc + 8 * 3600) / 86400 + 4) % 7;
        return weekday >= 1 && weekday <= 5 ? 900 : 0;
    }
    default: return 0;
    }
}

static int64_t next_quote_due(int interval, int64_t started, int64_t finished)
{
    if (!interval) return NEVER;
    int64_t period = interval * 1000LL;
    /* Short periods run start to start. An overrun restarts the periodic timer at completion. */
    if ((interval == 1 || interval == 3) && finished - started < period) return started + period;
    return finished + period;
}

static int64_t eligible_at(int64_t due, int64_t earliest)
{
    return due > earliest ? due : earliest;
}

static TickType_t poll_wait_ticks(int64_t quote_at, int64_t chart_at)
{
    int64_t next = quote_at < chart_at ? quote_at : chart_at;
    int64_t ms = next - monotonic_ms();
    if (ms <= 0) return 1; /* A serial request or checkpoint passed the deadline. */
    if (ms > 1000) ms = 1000; /* Recheck the session, network and configuration. */
    return (TickType_t)((ms * configTICK_RATE_HZ + 999) / 1000);
}

static int64_t retry_time(unsigned *failures, int interval, int64_t now)
{
    static const unsigned seconds[] = {5, 10, 30, 60};
    unsigned i = *failures;
    if (i < 4) ++*failures;
    if (!interval && i >= 3) return NEVER;
    if (interval >= 900 && i >= 3) return now + interval * 1000;
    return now + 1000 * seconds[i < 4 ? i : 3];
}

static time_t expected_close(market_session_t session, const security_t *detail, time_t wall)
{
    bool closed = session == MARKET_CLOSED || session == MARKET_REGULAR_CLOSE || session == MARKET_WAIT_AFTER;
    if (!closed) return 0;
    time_t midnight = (wall + 28800) / 86400 * 86400 - 28800;
    bool extended = session == MARKET_CLOSED && detail &&
                    market_session(midnight + 15 * 3600 + 600, detail) == MARKET_AFTER_HOURS;
    return midnight + 15 * 3600 + (extended ? 1800 : 0);
}

static int64_t cached_chart_due(const security_t *s, chart_period_t period, int interval, time_t now)
{
    /* Only the worker modifies chart slots. UI readers exclusively copy under cache_mutex. */
    int i = chart_index(s->symbol, period);
    if (i < 0) return 0;
    const chart_slot_t *slot = &memory->cache[i];
    if ((now + 28800) / 86400 != (slot->data.fetched + 28800) / 86400) return 0;
    return interval ? slot->received_ms + (period == PERIOD_MINUTE ? 60000 : 300000) : NEVER;
}

static bool any_snapshot(const security_t **list, size_t n)
{
    quote_t q;
    for (size_t i = 0; i < n; ++i) if (dash_quote_get(list[i]->symbol, &q)) return true;
    return false;
}

static void set_busy(uint32_t version, bool active)
{
    portENTER_CRITICAL(&lock);
    busy_version = version;
    busy = active;
    portEXIT_CRITICAL(&lock);
}

typedef struct {
    time_t quiet_window;
    int64_t due, earliest;
    unsigned errors;
    uint32_t manual_version;
} sector_poll_t;

/* Each non-trading window gets one snapshot opportunity. The regular close and
 * later closed stages share one window; flipping pages preserves that decision. */
static time_t sector_quiet_window(market_session_t session, time_t wall)
{
    if (sector_live(session)) return 0;
    time_t midnight = (wall + 28800) / 86400 * 86400 - 28800;
    if (session == MARKET_WAIT_OPEN) return midnight + 9 * 3600 + 25 * 60;
    if (session == MARKET_LUNCH) return midnight + 11 * 3600 + 30 * 60;
    if (session >= MARKET_REGULAR_CLOSE) return midnight + 15 * 3600;
    return midnight;
}

/* Only the worker writes sector_cache. Check both the batch timestamp and the
 * retained codes: a newly arrived code must not mask a regression in another row. */
static bool sector_times_current(const sector_snapshot_t *next)
{
    if (next->asof < sector_cache.asof) return false;
    for (size_t i = 0; i < next->count; ++i) {
        for (size_t j = 0; j < sector_cache.count; ++j) {
            if (!strcmp(next->rows[i].code, sector_cache.rows[j].code) &&
                next->rows[i].asof < sector_cache.rows[j].asof) return false;
        }
    }
    return true;
}

static int64_t poll_sectors(sector_poll_t *poll, uint32_t version, market_session_t session,
                            time_t wall, int64_t now, bool force)
{
    time_t window = sector_quiet_window(session, wall);
    if (window != poll->quiet_window) {
        poll->quiet_window = window;
        int64_t expires = sector_received_ms + SECTOR_INTERVAL_MS;
        if (sector_received_ms >= 0 && now < expires) poll->due = window ? NEVER : expires;
        else if (!poll->errors || poll->due == NEVER) poll->due = 0;
    }
    if (force) poll->manual_version = version;
    int64_t due = eligible_at(poll->manual_version == version ? 0 : poll->due, poll->earliest);
    if (now < due || read_view().version != version) return due;
    poll->manual_version = 0;
    set_busy(version, true);
    size_t length = read_http(sector_url, "https://quote.eastmoney.com/", MARKET_SECTOR_BODY_LIMIT, version);
    sector_snapshot_t *next = &memory->incoming.sectors;
    bool valid = length && market_sector_parse(memory->body, length, time(NULL), next) && sector_times_current(next);
    time_t oldest = valid ? next->asof : 0;
    if (valid) {
        for (size_t i = 0; i < next->count; ++i) if (next->rows[i].asof < oldest) oldest = next->rows[i].asof;
    }
    network_status_t net;
    dash_network_status(&net);
    now = monotonic_ms();
    portENTER_CRITICAL(&lock);
    bool current = view.version == version;
    if (current) {
        valid = valid && net.online;
        sector_failed = !valid;
        if (valid) {
            sector_cache = *next;
            sector_oldest = oldest;
            sector_received_ms = now;
        }
    }
    busy = false;
    portEXIT_CRITICAL(&lock);
    poll->earliest = now + 1200;
    if (current) {
        if (valid) {
            poll->errors = 0;
            poll->due = window ? NEVER : now + SECTOR_INTERVAL_MS;
        } else {
            poll->due = window ? NEVER : retry_time(&poll->errors, SECTOR_INTERVAL_MS / 1000, now);
        }
    }
    return eligible_at(poll->due, poll->earliest);
}

static void market_worker(void *unused)
{
    (void)unused;
    int64_t quote_due = 0, chart_due = 0, checkpoint = 0, earliest_quote = 0, earliest_chart = 0;
    int64_t last_success = -1;
    unsigned quote_errors = 0, chart_errors = 0, close_rechecks = 0;
    uint32_t last_version = 0, last_revision = 0, last_pf_revision = 0;
    int last_source = -1;
    market_session_t last_session = MARKET_NO_TIME;
    source_state_t src = {0};
    sector_poll_t sectors = {0};
    bool connected = false, first_snapshot = true;
    while (true) {
        view_t v = read_view();
        if (!v.awake) {
            release_client();
            set_status(v.version, "息屏");
            connected = false;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        dash_config_get(&memory->config);
        dash_portfolio_get(&memory->portfolio);
        const security_t *list[DASH_QUOTES_MAX];
        size_t count = subscriptions(&v, list);
        network_status_t network;
        dash_network_status(&network);
        time_t wall = time(NULL);
        market_session_t session = market_session(wall, v.page == PAGE_DETAIL ? &v.selected : NULL);
        bool ready = network.online && session != MARKET_NO_TIME;
        int interval = quote_interval(session, wall);
        int64_t now = monotonic_ms();
        if (client && now - last_http_ms > 15000) release_client();
        bool new_view = v.version != last_version;
        bool new_cfg = memory->config.revision != last_revision || memory->portfolio.revision != last_pf_revision;
        bool boundary = session != last_session;
        int mode = memory->config.source_mode;
        if (last_source != mode) { src = (source_state_t){0}; last_source = mode; }
        portENTER_CRITICAL(&lock);
        bool force = manual && view.version == v.version;
        if (force) manual = false;
        portEXIT_CRITICAL(&lock);
        const security_t *chart = chart_security(&v);
        bool activated = new_view || new_cfg || (!connected && ready);
        if (activated || boundary || force) {
            quote_due = 0;
            quote_errors = chart_errors = close_rechecks = 0;
            chart_due = chart ? cached_chart_due(chart, v.period, interval, wall) : NEVER;
            if (force || boundary || (!connected && ready)) chart_due = 0;
            if (session == MARKET_HOLIDAY && !force) {
                quote_due = chart_due = NEVER;
                set_status(v.version, any_snapshot(list, count) ? "休市快照" : "休市 · 可刷新");
            }
            if (new_view || new_cfg) last_success = -1;
        }
        int64_t sector_at = NEVER;
        if (!ready) {
            if (connected) release_client();
            set_status(v.version, network.online ? "待校时" : (any_snapshot(list, count) ? "离线快照" : "等待联网"));
        } else if (v.sectors) {
            sector_at = poll_sectors(&sectors, v.version, session, wall, now, force);
            now = monotonic_ms();
        } else if (!count) {
            set_status(v.version, v.page == PAGE_WATCH ? "自选为空" : v.page == PAGE_PORTFOLIO ? "持仓为空" : "已联网");
        } else {
            bool quote_work = now >= eligible_at(quote_due, earliest_quote);
            bool chart_work = chart && now >= eligible_at(chart_due, earliest_chart);
            if (quote_work || chart_work) set_busy(v.version, true);
            if (quote_work) {
                int64_t started = monotonic_ms();
                batch_t result = update_quotes(&src, list, count, v.version);
                now = monotonic_ms();
                earliest_quote = now + 1200;
                if (result.valid) {
                    quote_errors = 0;
                    last_success = now;
                    quote_due = next_quote_due(interval, started, now);
                    /* A forced refresh observes the 1.2 s cooldown unless the regular poll is due sooner. */
                    if (quote_due < earliest_quote) earliest_quote = quote_due;
                    time_t cutoff = expected_close(session, v.page == PAGE_DETAIL ? &v.selected : NULL, wall);
                    bool late_close = result.oldest < cutoff;
                    if (late_close && close_rechecks < 2) {
                        ++close_rechecks;
                        quote_due = now + close_rechecks * 60000;
                        if (chart) chart_due = quote_due;
                    }
                    if (result.published && first_snapshot) {
                        first_snapshot = false;
                        checkpoint = 0;
                    }
                    int age_limit = memory->config.refresh_sec * 3;
                    if (age_limit < 30) age_limit = 30;
                    if (!result.published) set_status(v.version, "报价未更新");
                    else if (result.valid < count) set_status(v.version, "部分报价暂缺");
                    else if (late_close || (interval && interval <= 30 && wall - result.oldest > age_limit)) set_status(v.version, "报价滞后");
                    else set_status(v.version, result.sina ? "新浪" : "腾讯");
                } else {
                    quote_due = session == MARKET_HOLIDAY ? NEVER : retry_time(&quote_errors, interval, now);
                    int delay_ms = memory->config.refresh_sec * 3000;
                    if (delay_ms < 30000) delay_ms = 30000;
                    if (interval && last_success >= 0 && now - last_success >= delay_ms) set_status(v.version, "更新延迟");
                    else set_status(v.version, any_snapshot(list, count) ? "上次快照" : "报价暂缺");
                }
            }
            if (chart_work && read_view().version == v.version) {
                bool success = fetch_chart(chart, v.period);
                now = monotonic_ms();
                earliest_chart = now + 1200;
                if (success) {
                    chart_errors = 0;
                    chart_due = interval ? now + (v.period == PERIOD_MINUTE ? 60000 : 300000) : NEVER;
                    if (!interval && close_rechecks && quote_due != NEVER) chart_due = quote_due;
                } else chart_due = session == MARKET_HOLIDAY ? NEVER : retry_time(&chart_errors, interval, now);
            }
            if (quote_work || chart_work) set_busy(v.version, false);
        }
        bool closed = session == MARKET_REGULAR_CLOSE || session == MARKET_WAIT_AFTER || session == MARKET_CLOSED;
        if (now >= checkpoint || (new_cfg && (last_revision || last_pf_revision)) || (boundary && closed)) {
            dash_quotes_checkpoint();
            checkpoint = now + 900000;
        }
        last_version = v.version;
        last_revision = memory->config.revision;
        last_pf_revision = memory->portfolio.revision;
        last_session = session;
        connected = ready;
        TickType_t wait = pdMS_TO_TICKS(1000);
        if (ready && v.sectors) wait = poll_wait_ticks(sector_at, NEVER);
        else if (ready && count) {
            int64_t chart_at = chart ? eligible_at(chart_due, earliest_chart) : NEVER;
            wait = poll_wait_ticks(eligible_at(quote_due, earliest_quote), chart_at);
        }
        ulTaskNotifyTake(pdTRUE, wait);
    }
}

void dash_data_start(void)
{
    portENTER_CRITICAL(&lock);
    bool launch = !starting && !worker;
    if (launch) starting = true;
    portEXIT_CRITICAL(&lock);
    if (!launch) return;
    if (!cache_mutex) cache_mutex = xSemaphoreCreateMutex();
    if (cache_mutex && !memory) {
        xSemaphoreTake(cache_mutex, portMAX_DELAY);
        memory = heap_caps_calloc(1, sizeof(*memory), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        xSemaphoreGive(cache_mutex);
    }
    TaskHandle_t task = NULL;
    if (memory) xTaskCreate(market_worker, "market", 8192, NULL, 4, &task);
    portENTER_CRITICAL(&lock);
    worker = task;
    starting = false;
    if (!task) {
        status = "行情内存不足";
        sector_failed = true;
    }
    portEXIT_CRITICAL(&lock);
    if (!task) ESP_LOGE("market", "Cannot allocate market buffers or worker");
}
