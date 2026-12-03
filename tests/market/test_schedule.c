/* Include the real worker to exercise the entire quote universe in one batch,
 * in addition to the page-scoped subscriptions that users normally see. */
#include "../../main/market.c"

#include <assert.h>
#include <setjmp.h>
#include <string.h>

/* Run the real worker synchronously with scripted transport delays, checkpoint latency and RTOS waits. */
static const time_t midnight = 1796140800; /* 2026-12-02 in China */
static time_t wall_start;
static int elapsed, stop_at, checkpoint_ms, cleanup_ms;
static jmp_buf stopped;
static void (*worker_entry)(void *);
static unsigned notifications, waits;
static bool online = true;
static dash_config_t config = {.revision = 1, .refresh_sec = 1, .count = 1, .watch = {{"sh510300", "ETF", ASSET_ETF}}};
static dash_portfolio_t portfolio = {.revision = 1};
const security_t dash_indices[3] = {{"sh000001", "SH", ASSET_INDEX}, {"sz399001", "SZ", ASSET_INDEX},
                                    {"sz399006", "CYB", ASSET_INDEX}};
static quote_t quotes[DASH_QUOTES_MAX], saved_quotes[DASH_QUOTES_MAX];
static unsigned quote_writes, checkpoints;
static const char index_symbols[] = "sh000001,sz399001,sz399006";

typedef enum { TENCENT, SINA, MINUTE, DAY, INDEX_QUOTES, INDEX_CHART, SECTOR } feed_t;
static const char *const body[] = {
    [TENCENT] = "v_sh510300=\"1~ETF~510300~4.151~4.159~4.156~1~0~0~"
                "4.150~5~0~0~0~0~0~0~0~0~4.151~1~0~0~0~0~0~0~0~0~~20261202090000\";",
    [SINA] = "var hq_str_sh510300=\"ETF,4.156,4.159,4.151,4.168,4.128,4.150,4.151,100,400,"
             "0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2026-12-02,09:00:00,00\";",
    [MINUTE] = "{\"code\":0,\"data\":{\"sh510300\":{\"data\":{\"date\":\"20261202\",\"data\":[\"0930 4.151 8 3200\"]}}}}",
    [DAY] = "{\"code\":0,\"data\":{\"sh510300\":{\"qfqday\":[[\"2026-12-02\",4.15,4.15,4.16,4.12,8]]}}}",
    [INDEX_QUOTES] = "v_sh000001=\"1~SH~000001~3100~3050~3070~1~0~0~"
                     "0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~~20261202100000\";",
    [INDEX_CHART] = "{\"code\":0,\"data\":{\"sh000001\":{\"data\":{\"date\":\"20261202\",\"data\":[\"0930 3100 8 3200\"]}}}}",
    [SECTOR] = NULL, /* normally generated from the simulated source clock */
};
typedef enum { FIXED, CHUNKED, DECLARED_TOO_LARGE, CHUNK_TOO_LARGE, INCOMPLETE } framing_t;
typedef struct {
    feed_t feed;
    int at, duration, status;
    const char *payload, *connection;
    char symbols[9 * DASH_QUOTES_MAX];
    int stamp_offset, second_offset;
    size_t response_bytes;
    char minute_symbol[10];
    const char *quote_stamp;
    int minute_date, minute_rows, timeout_limit;
    framing_t framing;
} request_t;
static request_t requests[320];
static unsigned request_count, next_request;

static request_t *expect_http(feed_t feed, int at, int duration, int status)
{
    assert(request_count < sizeof(requests) / sizeof(requests[0]));
    request_t *r = &requests[request_count++];
    *r = (request_t){.feed = feed, .at = at, .duration = duration, .status = status, .payload = body[feed]};
    return r;
}

/* Independently script both the complete outgoing symbol list and the source rows. */
static request_t *expect_quotes(feed_t feed, int at, int duration, int status, const char *symbols)
{
    assert(feed == TENCENT || feed == SINA || feed == INDEX_QUOTES);
    request_t *r = expect_http(feed, at, duration, status);
    assert(strlen(symbols) < sizeof(r->symbols));
    strcpy(r->symbols, symbols);
    r->payload = NULL; /* Generate valid rows in reverse request order. */
    return r;
}

typedef enum { REFRESH, WATCH, DETAIL, SETTINGS, SLEEP, WAKE, ONLINE, SELECT_ONE_SECOND,
               SECTORS, INDICES, SECTOR_SLEEP, OFFLINE, WATCH_WITH_SECTORS, CHECK_SECTOR, SAVE_BAR,
               PORTFOLIO, HELD_DETAIL, PORTFOLIO_SLEEP, REPLACE_HOLDING, PORTFOLIO_PREFS,
               RETYPE_HOLDING, CLEAR_HOLDINGS, ADD_HOLDING, REORDER_HOLDINGS, PORTFOLIO_NOTICE,
               CHECK_STATUS, CHECK_CHECKPOINT, VISIBLE, CHECK_SPARK, SET_WALL, REMOVE_WATCH } action_t;
typedef struct {
    int at;
    action_t action;
    sector_state_t state;
    int source_second, fetched_second;
    const char *bar;
    unsigned checkpoints;
    const char *saved_symbol;
    bool saved;
    int first, count;
    bool reverse;
    time_t day;
    uint32_t generation;
} event_t;
static event_t events[48];
static const char *saved_bar;
static unsigned event_count, next_event;

static void event(int at, action_t action)
{
    assert(event_count < sizeof(events) / sizeof(events[0]) && (!event_count || events[event_count - 1].at <= at));
    events[event_count++] = (event_t){.at = at, .action = action};
}

static quote_t *find_quote(quote_t *cache, const char *symbol)
{
    for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) if (!strcmp(cache[i].symbol, symbol)) return &cache[i];
    return NULL;
}

static bool store_tracks(const char *symbol)
{
    for (size_t i = 0; i < 3; ++i) if (!strcmp(symbol, dash_indices[i].symbol)) return true;
    for (size_t i = 0; i < config.count; ++i) if (!strcmp(symbol, config.watch[i].symbol)) return true;
    for (size_t i = 0; i < portfolio.count; ++i) if (!strcmp(symbol, portfolio.items[i].security.symbol)) return true;
    return false;
}

static void portfolio_saved(void)
{
    /* A successful save prunes the RAM cache before the LAN handler signals the worker. */
    ++portfolio.revision;
    for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
        if (quotes[i].symbol[0] && !store_tracks(quotes[i].symbol)) quotes[i] = (quote_t){0};
    }
    dash_data_portfolio_changed();
}

static void status_at(int at, const char *text)
{
    event(at, CHECK_STATUS);
    events[event_count - 1].bar = text;
}

static void checkpoint_at(int at, unsigned calls, const char *symbol, bool saved)
{
    event(at, CHECK_CHECKPOINT);
    event_t *e = &events[event_count - 1];
    e->checkpoints = calls;
    e->saved_symbol = symbol;
    e->saved = saved;
}

static void snapshot_at(int at, sector_state_t state, int source_second, int fetched_second, const char *bar)
{
    event(at, CHECK_SECTOR);
    event_t *e = &events[event_count - 1];
    e->state = state;
    e->source_second = source_second;
    e->fetched_second = fetched_second;
    e->bar = bar;
}

static void check_snapshot(const event_t *e)
{
    sector_snapshot_t s;
    memset(&s, 0xa5, sizeof(s));
    sector_state_t state = dash_sector_get(&s);
    if (state != e->state || (e->bar && strcmp(e->bar, dash_data_status()))) {
        fprintf(stderr, "At %d ms expected sector state %d (%s), got %d (%s)\n", elapsed,
                e->state, e->bar ? e->bar : "any", state, dash_data_status());
        abort();
    }
    if (e->fetched_second < 0) {
        assert(!s.count && !s.asof && !s.fetched);
        for (size_t i = 0; i < DASH_SECTOR_MAX; ++i) assert(!s.rows[i].code[0] && !s.rows[i].asof);
    } else {
        assert(s.count == 2 && s.asof == wall_start + e->source_second && s.fetched == wall_start + e->fetched_second);
        assert(!strcmp(s.rows[0].code, "BK1201") && !strcmp(s.rows[0].name, "电子") &&
               s.rows[0].turnover == 20000000000.0 && s.rows[0].change_pct == -2.15 && s.rows[0].asof == s.asof);
        assert(!strcmp(s.rows[1].code, "BK1036") && s.rows[1].turnover == 10000000000.0 && s.rows[1].asof == s.asof);
    }
}

static void show_watch_range(int first, int count, bool reverse)
{
    char symbols[DASH_WATCH_MAX][10];
    assert(first >= 0 && count >= 0 && first + count <= config.count);
    for (int i = 0; i < count; ++i)
        strcpy(symbols[i], config.watch[first + (reverse ? count - 1 - i : i)].symbol);
    dash_watch_spark_view(count ? symbols : NULL, (size_t)count);
}

static int minute_position(int i)
{
    if (i <= 120) return 9 * 60 + 30 + i;
    if (i <= 241) return 13 * 60 + i - 121;
    return 15 * 60 + 5 + i - 242;
}
static int minute_price(int i) { return 100 + (17 * i) % 71; }

static void check_spark(const event_t *e)
{
    dash_watch_spark_t s;
    memset(&s, 0xa5, sizeof(s));
    bool found = dash_watch_spark_get(e->saved_symbol, &s);
    int count = e->count < DASH_SPARK_POINTS ? e->count : DASH_SPARK_POINTS;
    if (found != (count > 0) || s.count != count || dash_watch_spark_generation() != e->generation) {
        fprintf(stderr, "At %d ms %s expected %d points, generation %u; got %d, %u\n", elapsed,
                e->saved_symbol, count, (unsigned)e->generation, s.count, (unsigned)dash_watch_spark_generation());
        abort();
    }
    for (int i = 0; i < count; ++i) {
        int index = i * (e->count - 1) / (count - 1);
        assert(s.points[i].asof == e->day + 60 * minute_position(index));
        assert(s.points[i].price == minute_price(index));
    }
}

static void advance_to(int until, bool interruptible)
{
    while (next_event < event_count && events[next_event].at <= until) {
        event_t e = events[next_event++];
        assert(e.at >= elapsed);
        elapsed = e.at;
        switch (e.action) {
        case VISIBLE: show_watch_range(e.first, e.count, e.reverse); break;
        case CHECK_SPARK: check_spark(&e); break;
        case SET_WALL:
            wall_start = e.day - elapsed / 1000;
            dash_data_portfolio_changed(); /* Wake the worker to observe the clock change. */
            break;
        case REMOVE_WATCH:
            assert(config.count == 1);
            config.count = 0;
            ++config.revision;
            dash_data_portfolio_changed();
            break;
        case REFRESH: dash_data_refresh(); break;
        case WATCH: case WAKE: dash_data_view(PAGE_WATCH, NULL, PERIOD_MINUTE, true, false); break;
        case DETAIL: dash_data_view(PAGE_DETAIL, &config.watch[0], PERIOD_MINUTE, true, false); break;
        case SETTINGS: dash_data_view(PAGE_SETTINGS, NULL, PERIOD_MINUTE, true, false); break;
        case SLEEP: dash_data_view(PAGE_WATCH, NULL, PERIOD_MINUTE, false, false); break;
        case ONLINE: online = true; break;
        case OFFLINE: online = false; break;
        case SECTORS: dash_data_view(PAGE_MARKET, NULL, PERIOD_MINUTE, true, true); break;
        case INDICES: dash_data_view(PAGE_MARKET, NULL, PERIOD_MINUTE, true, false); break;
        case SECTOR_SLEEP: dash_data_view(PAGE_MARKET, NULL, PERIOD_MINUTE, false, true); break;
        case WATCH_WITH_SECTORS: dash_data_view(PAGE_WATCH, NULL, PERIOD_MINUTE, true, true); break;
        case PORTFOLIO: dash_data_view(PAGE_PORTFOLIO, NULL, PERIOD_MINUTE, true, false); break;
        case HELD_DETAIL: dash_data_view(PAGE_DETAIL, &portfolio.items[0].security, PERIOD_MINUTE, true, false); break;
        case PORTFOLIO_SLEEP: dash_data_view(PAGE_PORTFOLIO, NULL, PERIOD_MINUTE, false, false); break;
        case REPLACE_HOLDING:
            assert(portfolio.count == 1 && !strcmp(portfolio.items[0].security.symbol, "sh600519"));
            portfolio.items[0].security = (security_t){"sh113050", "Bond", ASSET_BOND};
            portfolio_saved();
            break;
        case RETYPE_HOLDING:
            portfolio.items[0].security.kind = ASSET_BOND;
            portfolio_saved();
            break;
        case CLEAR_HOLDINGS:
            portfolio.count = 0;
            portfolio_saved();
            break;
        case ADD_HOLDING:
            assert(!portfolio.count);
            portfolio.items[portfolio.count++] = (position_t){.security = {"sh510300", "ETF", ASSET_ETF}, .shares = 100};
            portfolio_saved();
            break;
        case REORDER_HOLDINGS: {
            assert(portfolio.count == 2);
            position_t first = portfolio.items[0];
            ++first.shares;
            first.cost_milli = -12500;
            strcpy(first.security.name, "New alias");
            portfolio.items[0] = portfolio.items[1];
            portfolio.items[1] = first;
            portfolio_saved();
            break;
        }
        case PORTFOLIO_PREFS:
            portfolio.privacy_mask = !portfolio.privacy_mask;
            ++portfolio.sort_mode;
            ++portfolio.col_mode;
            ++portfolio.cash_cent;
            ++portfolio.revision;
            break;
        case PORTFOLIO_NOTICE: dash_data_portfolio_changed(); break;
        case CHECK_STATUS:
            if (strcmp(e.bar, dash_data_status())) {
                fprintf(stderr, "At %d ms expected %s, got %s\n", elapsed, e.bar, dash_data_status());
                abort();
            }
            break;
        case CHECK_CHECKPOINT:
            if (checkpoints != e.checkpoints || (find_quote(saved_quotes, e.saved_symbol) != NULL) != e.saved) {
                fprintf(stderr, "At %d ms expected %u checkpoints (%s saved=%d), got %u (saved=%d)\n",
                        elapsed, e.checkpoints, e.saved_symbol, e.saved, checkpoints, find_quote(saved_quotes, e.saved_symbol) != NULL);
                abort();
            }
            break;
        case CHECK_SECTOR: check_snapshot(&e); break;
        case SAVE_BAR: saved_bar = dash_data_status(); break;
        case SELECT_ONE_SECOND:
            config.refresh_sec = 1;
            ++config.revision;
            dash_data_refresh();
            break;
        }
        if (interruptible && notifications) return;
    }
    elapsed = until;
}

int64_t esp_timer_get_time(void) { return (5000000000LL + elapsed) * 1000; }
time_t worker_time(time_t *out)
{
    time_t now = wall_start + elapsed / 1000;
    if (out) *out = now;
    return now;
}

int xTaskCreate(void (*fn)(void *), const char *name, unsigned stack, void *arg, int priority, TaskHandle_t *task)
{
    assert(!worker_entry && name && stack && !arg && priority);
    worker_entry = fn;
    *task = &worker_entry;
    return 1;
}
void xTaskNotifyGive(TaskHandle_t task) { assert(task == &worker_entry); ++notifications; }
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks)
{
    assert(clear && ticks && (ticks <= configTICK_RATE_HZ || ticks == portMAX_DELAY));
    if (saved_bar) { /* After the outdated HTTP completes, before the worker services the new view. */
        assert(!strcmp(saved_bar, dash_data_status()));
        saved_bar = NULL;
    }
    /* Bound wakeups even when every work deadline is disabled or overdue. */
    assert(++waits < 10 + 2 * (request_count + event_count + (unsigned)stop_at / 1000));
    int64_t until = (int64_t)elapsed + (int64_t)ticks * 1000 / configTICK_RATE_HZ;
    if (!notifications) advance_to(until < stop_at ? (int)until : stop_at, true);
    if (elapsed >= stop_at) longjmp(stopped, 1);
    unsigned result = notifications;
    notifications = 0;
    return result;
}

void dash_store_revisions(uint32_t *cfg, uint32_t *pf)
{
    assert(cfg && pf); /* Both output pointers are mandatory in the production store. */
    *cfg = config.revision;
    *pf = portfolio.revision;
}
void dash_config_get(dash_config_t *out) { *out = config; }
void dash_portfolio_get(dash_portfolio_t *out) { *out = portfolio; }
void dash_network_status(network_status_t *out) { *out = (network_status_t){.online = online}; }
bool dash_quote_get(const char *symbol, quote_t *out)
{
    const quote_t *q = find_quote(quotes, symbol);
    if (!q) return false;
    *out = *q;
    return true;
}
void dash_quote_put(const quote_t *q)
{
    if (!store_tracks(q->symbol)) return; /* A removed holding's in-flight response is discarded. */
    quote_t *slot = find_quote(quotes, q->symbol);
    if (!slot) slot = find_quote(quotes, "");
    assert(slot);
    *slot = *q;
    ++quote_writes;
}
void dash_quotes_checkpoint(void)
{
    ++checkpoints;
    memcpy(saved_quotes, quotes, sizeof(saved_quotes));
    advance_to(elapsed + checkpoint_ms, false);
}

static struct fake_http {
    feed_t feed;
    const request_t *reply;
    const char *payload;
    size_t pos;
    bool in_flight, referer_set;
    esp_err_t (*on_event)(esp_http_client_event_t *);
    char host[48];
    const char *user_agent;
    size_t tx_bytes, request_line;
    int timeout_ms;
} http;
static unsigned host_switches, same_host_reuses;
static char sector_body[MARKET_SECTOR_BODY_LIMIT + 2];

esp_err_t esp_crt_bundle_attach(void *config_ptr) { (void)config_ptr; return ESP_OK; }
esp_err_t esp_http_client_set_url(esp_http_client_handle_t client, const char *url)
{
    static const char eastmoney[] = "https://push2.eastmoney.com/api/qt/clist/get?pn=1&pz=9&po=1&np=1&fltt=2&invt=2"
        "&fid=f6&fs=m%3A90%2Bt%3A2%2Bf%3A%2150&fields=f12%2Cf14%2Cf3%2Cf6%2Cf124";
    assert(!client->in_flight && !strncmp(url, "https://", 8));
    char host[sizeof(client->host)];
    assert(sscanf(url + 8, "%47[^/]", host) == 1);
    if (*client->host) {
        if (!strcmp(host, client->host)) ++same_host_reuses;
        else ++host_switches; /* IDF 5.5.3 set_url closes TLS and replaces the Host header. */
    }
    strcpy(client->host, host);
    client->request_line = strlen("GET  HTTP/1.1\r\n") + strlen(strchr(url + 8, '/'));
    client->referer_set = false;
    if (!strcmp(host, "qt.gtimg.cn") || !strcmp(host, "hq.sinajs.cn")) {
        bool sina = !strcmp(host, "hq.sinajs.cn");
        const char *prefix = sina ? "https://hq.sinajs.cn/list=" : "https://qt.gtimg.cn/q=";
        assert(!strncmp(url, prefix, strlen(prefix)) && next_request < request_count);
        const char *symbols = url + strlen(prefix);
        client->feed = sina ? SINA : !strcmp(symbols, index_symbols) ? INDEX_QUOTES : TENCENT;
        const request_t *r = &requests[next_request];
        const char *want = r->symbols[0] ? r->symbols : r->feed == INDEX_QUOTES ? index_symbols : "sh510300";
        if (strcmp(symbols, want)) {
            fprintf(stderr, "Quote request at %d ms expected %s, got %s\n", elapsed, want, symbols);
            abort();
        }
    } else if (!strcmp(url, eastmoney)) client->feed = SECTOR;
    else if (strstr(url, "/minute/query?")) {
        static const char prefix[] = "https://web.ifzq.gtimg.cn/appstock/app/minute/query?code=";
        assert(!strncmp(url, prefix, sizeof(prefix) - 1) && next_request < request_count);
        const request_t *r = &requests[next_request];
        const char *want = r->minute_symbol[0] ? r->minute_symbol : r->feed == INDEX_CHART ? "sh000001" : "sh510300";
        assert(!strcmp(url + sizeof(prefix) - 1, want));
        client->feed = !strcmp(want, "sh000001") ? INDEX_CHART : MINUTE;
    }
    else {
        assert(!strcmp(url, "https://web.ifzq.gtimg.cn/appstock/app/fqkline/get?param=sh510300,day,,,120,qfq"));
        client->feed = DAY;
    }
    return ESP_OK;
}
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    assert(cfg->crt_bundle_attach == esp_crt_bundle_attach && cfg->transport_type == HTTP_TRANSPORT_OVER_SSL &&
           cfg->disable_auto_redirect && cfg->timeout_ms == 5000 && !http.host[0]);
    http.tx_bytes = cfg->buffer_size_tx;
    http.user_agent = cfg->user_agent;
    http.on_event = cfg->event_handler;
    esp_http_client_set_url(&http, cfg->url);
    return &http;
}
esp_err_t esp_http_client_set_header(esp_http_client_handle_t client, const char *key, const char *value)
{
    const char *want = client->feed == SECTOR ? "https://quote.eastmoney.com/" :
                       client->feed == SINA ? "https://finance.sina.com.cn/" : "https://gu.qq.com/";
    assert(!strcmp(key, "Referer") && !strcmp(value, want));
    size_t headers = sizeof("Host: \r\nUser-Agent: \r\nReferer: \r\n\r\n") + strlen(client->host) +
                     strlen(client->user_agent) + strlen(value);
    assert(client->request_line + headers <= client->tx_bytes);
    client->referer_set = true;
    return ESP_OK;
}
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t client, int ms)
{
    assert(client && ms > 0 && ms <= 5000);
    client->timeout_ms = ms;
    return ESP_OK;
}
static char quote_body[QUOTE_BODY_LIMIT + 2];

static size_t append_quote_row(size_t used, bool sina, const char *symbol, unsigned price)
{
    char *dst = quote_body + used;
    size_t room = sizeof(quote_body) - used;
    int n;
    if (sina) {
        n = snprintf(dst, room, "var hq_str_%s=\"S,100,99,%u,110,90,0,0,100,400,"
                     "0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2026-12-02,10:00:00,00\";\r\n", symbol, price);
    } else {
        n = snprintf(dst, room, "v_%s=\"1~S~%s~%u~99~100~1~0~0~"
                     "0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~0~~20261202100000\";\r\n", symbol, symbol + 2, price);
    }
    assert(n > 0 && (size_t)n < room);
    return used + (size_t)n;
}

static const char *quote_rows(const request_t *r)
{
    bool sina = r->feed == SINA;
    size_t used = append_quote_row(0, sina, "sz999999", 900); /* Unrequested but valid. */
    size_t csv_bytes = strlen(r->symbols) + 1, end = csv_bytes - 1;
    for (;;) {
        char symbol[9] = {0};
        assert(end >= 8);
        size_t start = end - 8;
        memcpy(symbol, r->symbols + start, 8);
        used = append_quote_row(used, sina, symbol, (unsigned)(100 + start / 9));
        used = append_quote_row(used, sina, symbol, 999); /* Second assignment must be ignored. */
        if (r->response_bytes) {
            /* Provider-specific trailing fields bring the entire response to an exact size. */
            size_t target = r->response_bytes * (csv_bytes - start) / csv_bytes;
            assert(target >= used && target < sizeof(quote_body));
            memmove(quote_body + target - 4, quote_body + used - 4, 5); /* closing quote, ;, CRLF, NUL */
            for (size_t i = used; i < target; ++i) quote_body[i - 4] = (i - used) % 2 ? '1' : (sina ? ',' : '~');
            used = target;
        }
        if (!start) return quote_body;
        assert(r->symbols[start - 1] == ',');
        end = start - 1;
    }
}

static const char *minute_rows(const request_t *r)
{
    static char json[MARKET_BODY_LIMIT];
    size_t used = (size_t)sprintf(json, "{\"code\":0,\"data\":{\"%s\":{\"data\":{\"date\":\"%08d\",\"data\":[",
                                  r->minute_symbol, r->minute_date);
    assert(r->minute_rows >= 0 && r->minute_rows <= 268);
    for (int i = r->minute_rows - 1; i >= 0; --i) {
        int minutes = minute_position(i);
        used += (size_t)sprintf(json + used, "%s\"%02d%02d %d %d 800\"", i == r->minute_rows - 1 ? "" : ",",
                                minutes / 60, minutes % 60, minute_price(i), i);
    }
    strcpy(json + used, "]}}}}");
    return json;
}

esp_err_t esp_http_client_open(esp_http_client_handle_t client, int length)
{
    assert(!length && client->referer_set && !client->in_flight && next_request < request_count);
    const request_t *r = &requests[next_request++];
    if (r->feed != client->feed || r->at != elapsed) {
        fprintf(stderr, "Request %u: expected feed %d at %d ms, got feed %d at %d ms\n",
                next_request, r->feed, r->at, client->feed, elapsed);
        abort();
    }
    client->in_flight = true;
    client->reply = r;
    client->payload = r->payload;
    if (r->timeout_limit) {
        assert(client->timeout_ms <= r->timeout_limit);
        if (r->duration > client->timeout_ms) {
            advance_to(elapsed + client->timeout_ms, false);
            return ESP_FAIL;
        }
    }
    if (r->quote_stamp) {
        strcpy(quote_body, r->payload);
        memcpy(strstr(quote_body, "20261202090000"), r->quote_stamp, 14);
        client->payload = quote_body;
    } else if (!r->payload && r->minute_symbol[0]) {
        client->payload = minute_rows(r);
    } else if (!r->payload && r->symbols[0]) {
        client->payload = quote_rows(r);
    } else if (!r->payload) {
        assert(r->feed == SECTOR);
        long long stamp = (long long)worker_time(NULL) + r->stamp_offset;
        snprintf(sector_body, sizeof(sector_body), "{\"rc\":0,\"data\":{\"total\":496,\"diff\":["
                 "{\"f12\":\"BK1036\",\"f14\":\"半导体\",\"f3\":1.2,\"f6\":10000000000,\"f124\":%lld},"
                 "{\"f12\":\"BK1201\",\"f14\":\"电子\",\"f3\":-2.15,\"f6\":20000000000,\"f124\":%lld}]}}",
                 stamp + r->second_offset, stamp);
        client->payload = sector_body;
    }
    if (r->framing == CHUNK_TOO_LARGE) {
        memset(sector_body, ' ', sizeof(sector_body) - 1);
        sector_body[sizeof(sector_body) - 1] = 0;
    }
    client->pos = 0;
    advance_to(elapsed + r->duration, false);
    return ESP_OK;
}
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t client)
{
    if (client->reply->connection) {
        esp_http_client_event_t e = {.event_id = HTTP_EVENT_ON_HEADER, .header_key = "cOnNeCtIoN",
                                     .header_value = client->reply->connection};
        assert(client->on_event(&e) == ESP_OK);
    }
    if (client->reply->framing == DECLARED_TOO_LARGE) return MARKET_SECTOR_BODY_LIMIT + 1;
    if (client->reply->framing == CHUNK_TOO_LARGE || client->reply->framing == CHUNKED) return 0;
    return (int64_t)strlen(client->payload);
}
int esp_http_client_get_status_code(esp_http_client_handle_t client) { return client->reply->status; }
int esp_http_client_read(esp_http_client_handle_t client, char *buffer, int length)
{
    const char *remaining = client->payload + client->pos;
    size_t n = strlen(remaining);
    if (n > (size_t)length) n = (size_t)length;
    memcpy(buffer, remaining, n);
    client->pos += n;
    if (!n) client->in_flight = false;
    return (int)n;
}
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t client)
{
    return !client->in_flight && client->reply->framing != INCOMPLETE;
}
void esp_http_client_cleanup(esp_http_client_handle_t client)
{
    client->in_flight = false;
    client->host[0] = 0;
    advance_to(elapsed + cleanup_ms, false);
}

static void cadence(int seconds)
{
    config.refresh_sec = seconds;
    checkpoint_ms = 183;
    const int durations[] = {137, 291, 60, 350};
    int at = 0;
    for (unsigned i = 0; i < sizeof(durations) / sizeof(durations[0]); ++i) {
        expect_http(TENCENT, at, durations[i], 200);
        at += seconds * 1000;
        if (seconds >= 5) at += durations[i];
    }
    stop_at = at - 1;
}

static void chart_cadence(bool minute)
{
    dash_data_view(PAGE_DETAIL, &config.watch[0], minute ? PERIOD_MINUTE : PERIOD_DAY, true, false);
    int seconds = minute ? 60 : 300;
    for (int i = 0; i <= seconds + 1; ++i) {
        expect_http(TENCENT, i * 1000, 80, 200);
        if (i == 0 || i == seconds) expect_http(minute ? MINUTE : DAY, i * 1000 + (i ? 190 : 80), 110, 200);
    }
    stop_at = (seconds + 2) * 1000 - 1;
}

static void full_universe(const security_t **list)
{
    size_t n = 0;
    for (size_t i = 0; i < 3; ++i) list[n++] = &dash_indices[i];
    config.count = DASH_WATCH_MAX;
    for (unsigned i = 0; i < config.count; ++i) {
        security_t *s = &config.watch[i];
        snprintf(s->symbol, sizeof(s->symbol), "sh%06u", 600000 + i);
        strcpy(s->name, "Watch stock");
        s->kind = ASSET_STOCK;
        list[n++] = s;
    }
    portfolio.count = DASH_POS_MAX;
    for (unsigned i = 0; i < portfolio.count; ++i) {
        security_t *s = &portfolio.items[i].security;
        snprintf(s->symbol, sizeof(s->symbol), "sz%06u", 1000 + i);
        strcpy(s->name, "Held stock");
        s->kind = ASSET_STOCK;
        portfolio.items[i].shares = 100;
        list[n++] = s;
    }
    assert(config.count == 30 && portfolio.count == 30 && n == DASH_QUOTES_MAX);
}

static request_t *expect_list(feed_t feed, int at, const security_t **list, size_t count)
{
    char csv[9 * DASH_QUOTES_MAX] = "";
    assert(count <= DASH_QUOTES_MAX);
    for (size_t i = 0; i < count; ++i) {
        assert(strlen(list[i]->symbol) == 8);
        if (i) strcat(csv, ",");
        strcat(csv, list[i]->symbol);
    }
    return expect_quotes(feed, at, 40, 200, csv);
}

static void full_batch(bool sina)
{
    wall_start = midnight + 10 * 3600;
    const security_t *list[DASH_QUOTES_MAX];
    full_universe(list);
    for (int i = 0; i < 4; ++i) {
        request_t *r = expect_list(sina ? SINA : TENCENT, i * 40, list, DASH_QUOTES_MAX);
        r->connection = "cLoSe";
        r->framing = i % 2 ? CHUNKED : FIXED;
        r->response_bytes = QUOTE_BODY_LIMIT + (i >= 2);
    }
    dash_data_start(); /* Allocate the same worker buffers as on the device. */
    for (int i = 0; i < 4; ++i) {
        batch_t batch = fetch_quotes(sina, list, DASH_QUOTES_MAX, true);
        if (i < 2) {
            assert(batch.valid == DASH_QUOTES_MAX && batch.published == DASH_QUOTES_MAX);
            assert(batch.oldest == wall_start && batch.sina == sina);
        } else assert(!batch.valid && !batch.published);
    }
    batch_t oversized = fetch_quotes(sina, list, DASH_QUOTES_MAX + 1, true);
    assert(!oversized.valid && !oversized.published);
    assert(quote_writes == 2 * DASH_QUOTES_MAX && !http.host[0] && !http.in_flight && next_request == request_count);
    for (size_t i = 0; i < DASH_QUOTES_MAX; ++i) {
        quote_t q;
        assert(dash_quote_get(list[i]->symbol, &q) && q.price == 100.0 + i && q.asof == wall_start);
        assert(!strcmp(q.source, sina ? "新浪" : "腾讯"));
    }
}

static void portfolio_scenario(const char *name)
{
    config.refresh_sec = 30;
    portfolio.count = 1;
    portfolio.items[0] = (position_t){.security = {"sh600519", "Stock", ASSET_STOCK}, .shares = 100};
    dash_data_view(PAGE_PORTFOLIO, NULL, PERIOD_MINUTE, true, false);
    if (!strcmp(name, "portfolio-capacity")) {
        const security_t *list[DASH_QUOTES_MAX];
        full_universe(list);
        dash_data_view(PAGE_CLOCK, NULL, PERIOD_MINUTE, true, false);
        expect_list(INDEX_QUOTES, 0, list, 3);
        event(2000, WATCH);
        expect_list(TENCENT, 2000, list + 3, DASH_WATCH_MAX);
        event(4000, PORTFOLIO);
        expect_list(TENCENT, 4000, list + 3 + DASH_WATCH_MAX, DASH_POS_MAX);
        stop_at = 5000;
    } else if (!strcmp(name, "portfolio-pages")) {
        /* The ETF is held only, the stock is watch-only and SZ000001 is shared. */
        config.count = 3;
        config.watch[0] = portfolio.items[0].security;
        config.watch[1] = (security_t){"sz000001", "Shared", ASSET_STOCK};
        config.watch[2] = config.watch[0];
        portfolio.count = 4;
        portfolio.items[0].security = (security_t){"sh510300", "ETF", ASSET_ETF};
        portfolio.items[1].security = config.watch[1];
        portfolio.items[2] = portfolio.items[1];
        portfolio.items[3].security = (security_t){"bad", "Invalid", ASSET_STOCK};
        dash_data_view(PAGE_WATCH, NULL, PERIOD_MINUTE, true, false);
        expect_quotes(TENCENT, 0, 40, 200, "sh600519,sz000001");
        event(2000, PORTFOLIO);
        expect_quotes(TENCENT, 2000, 40, 200, "sh510300,sz000001");
        event(4000, HELD_DETAIL);
        expect_quotes(TENCENT, 4000, 40, 200, "sh510300");
        expect_http(MINUTE, 4040, 40, 200);
        event(6000, INDICES);
        expect_quotes(INDEX_QUOTES, 6000, 40, 200, index_symbols);
        expect_http(INDEX_CHART, 6040, 40, 200);
        event(8000, SETTINGS);
        stop_at = 41000;
    } else if (!strcmp(name, "portfolio-empty")) {
        portfolio.count = 0;
        status_at(10, "持仓为空");
        event(3000, REFRESH);
        status_at(3100, "持仓为空");
        stop_at = 35000;
    } else if (!strcmp(name, "portfolio-change")) {
        expect_quotes(TENCENT, 0, 40, 200, "sh600519");
        checkpoint_at(50, 1, "sh600519", true);
        event(300, REPLACE_HOLDING); /* The new revision arrives during the quote cooldown. */
        checkpoint_at(310, 2, "sh600519", false);
        expect_quotes(TENCENT, 1240, 40, 200, "sh113050");
        checkpoint_at(1300, 3, "sh113050", true);
        event(2000, PORTFOLIO_PREFS);
        stop_at = 10000;
    } else if (!strcmp(name, "portfolio-unrelated")) {
        dash_data_view(PAGE_DETAIL, &config.watch[0], PERIOD_MINUTE, true, false);
        expect_quotes(TENCENT, 0, 40, 200, "sh510300");
        expect_http(MINUTE, 40, 40, 200);
        event(1500, REPLACE_HOLDING);
        checkpoint_at(1510, 2, "sh510300", true);
        event(2500, PORTFOLIO_PREFS);
        stop_at = 10000;
    } else if (!strcmp(name, "portfolio-inflight")) {
        expect_quotes(TENCENT, 0, 400, 200, "sh600519");
        event(100, REPLACE_HOLDING);
        checkpoint_at(401, 2, "sh600519", false); /* The notification survived the old HTTPS request. */
        expect_quotes(TENCENT, 1600, 40, 200, "sh113050");
        checkpoint_at(1650, 3, "sh113050", true);
        stop_at = 4000;
    } else if (!strcmp(name, "portfolio-membership")) {
        portfolio.items[0].security = (security_t){"sh113050", "Wrong type", ASSET_STOCK};
        expect_quotes(TENCENT, 0, 40, 200, "sh113050");
        event(2000, RETYPE_HOLDING); /* Same symbol, corrected quote units. */
        expect_quotes(TENCENT, 2000, 40, 200, "sh113050");
        event(3000, CLEAR_HOLDINGS);
        status_at(3010, "持仓为空");
        checkpoint_at(3020, 3, "sh113050", false);
        event(4500, ADD_HOLDING);
        expect_quotes(TENCENT, 4500, 40, 200, "sh510300");
        checkpoint_at(4550, 4, "sh510300", true);
        stop_at = 8000;
    } else if (!strcmp(name, "portfolio-unchanged")) {
        portfolio.count = 2;
        portfolio.items[1] = (position_t){.security = {"sh113050", "Bond", ASSET_BOND}, .shares = 10};
        expect_quotes(TENCENT, 0, 40, 200, "sh600519,sh113050");
        event(1500, REORDER_HOLDINGS); /* Also edits shares, cost and name. */
        event(1800, PORTFOLIO_NOTICE); /* Same committed revision, no second checkpoint. */
        checkpoint_at(1850, 2, "sh113050", true);
        event(2000, PORTFOLIO_PREFS);
        expect_quotes(TENCENT, 30040, 40, 200, "sh113050,sh600519");
        stop_at = 31000;
    } else if (!strcmp(name, "portfolio-offline")) {
        online = false;
        config.revision = portfolio.revision = 0; /* Zero is also a valid persisted revision. */
        quotes[0] = (quote_t){.symbol = "sh600519", .price = 100, .asof = wall_start};
        quotes[1] = (quote_t){.symbol = "sh510300", .price = 4, .asof = wall_start};
        status_at(10, "离线快照");
        checkpoint_at(20, 1, "sh600519", true);
        event(1750, REPLACE_HOLDING);
        status_at(1760, "等待联网"); /* The watch-only quote is still cached. */
        checkpoint_at(1770, 2, "sh600519", false);
        event(3500, ONLINE);
        expect_quotes(TENCENT, 3750, 40, 200, "sh113050");
        checkpoint_at(3800, 3, "sh113050", true);
        stop_at = 8000;
    } else if (!strcmp(name, "portfolio-asleep")) {
        expect_quotes(TENCENT, 0, 40, 200, "sh600519");
        event(200, PORTFOLIO_SLEEP); event(500, OFFLINE);
        event(1500, REPLACE_HOLDING); /* Only the LAN save notifies the sleeping worker. */
        checkpoint_at(1550, 2, "sh600519", false);
        status_at(1560, "息屏");
        event(3000, ONLINE); event(3500, PORTFOLIO);
        expect_quotes(TENCENT, 3500, 40, 200, "sh113050");
        checkpoint_at(3600, 3, "sh113050", true);
        stop_at = 8000;
    } else if (!strcmp(name, "portfolio-holiday")) {
        wall_start += 3 * 86400;
        quotes[0] = (quote_t){.symbol = "sh600519", .price = 100, .asof = wall_start - 3 * 86400};
        status_at(10, "休市快照");
        event(1000, REPLACE_HOLDING);
        status_at(1010, "休市 · 可刷新");
        event(2000, REFRESH);
        expect_quotes(TENCENT, 2000, 40, 200, "sh113050");
        stop_at = 120000;
    } else {
        assert(!strcmp(name, "portfolio-failover"));
        portfolio.count = 2;
        portfolio.items[0].security = config.watch[0];
        portfolio.items[1].security = (security_t){"sh113050", "Bond", ASSET_BOND};
        const char *symbols = "sh510300,sh113050";
        expect_quotes(TENCENT, 0, 40, 503, symbols);
        expect_quotes(TENCENT, 5040, 40, 503, symbols);
        expect_quotes(TENCENT, 15080, 40, 503, symbols);
        expect_quotes(SINA, 15120, 40, 200, symbols)->payload = body[SINA]; /* One missing row. */
        status_at(15170, "部分报价暂缺");
        expect_quotes(SINA, 45160, 40, 200, symbols);
        status_at(45210, "新浪");
        stop_at = 46000;
    }
}

static void sector_scenario(const char *name)
{
    dash_data_view(PAGE_MARKET, NULL, PERIOD_MINUTE, true, true);
    if (!strcmp(name, "sector-switch")) {
        dash_data_view(PAGE_MARKET, NULL, PERIOD_MINUTE, true, false);
        expect_http(INDEX_QUOTES, 0, 80, 200);
        expect_http(INDEX_CHART, 80, 50, 200);
        event(200, SECTORS);
        expect_http(SECTOR, 200, 40, 200);
        snapshot_at(201, SECTOR_WAITING, 0, -1, "更新中");
        snapshot_at(250, SECTOR_READY, 0, 0, "东方财富");
        event(300, INDICES); event(375, SECTORS); event(400, INDICES); event(450, SECTORS); event(500, SECTORS);
        expect_http(SECTOR, 60240, 80, 200);
        snapshot_at(60330, SECTOR_READY, 60, 60, "东方财富");
        event(61000, WATCH);
        expect_http(TENCENT, 61000, 40, 200);
        snapshot_at(61001, SECTOR_CACHED, 60, 60, "更新中");
        expect_http(TENCENT, 62000, 40, 200);
        event(62500, SECTORS); event(62900, WATCH);
        expect_http(TENCENT, 63000, 40, 200);
        stop_at = 63999;
    } else if (!strcmp(name, "sector-slow")) {
        expect_http(SECTOR, 0, 50, 200);
        snapshot_at(80, SECTOR_READY, 0, 0, "东方财富");
        event(200, REFRESH);
        expect_http(SECTOR, 1250, 3250, 200);
        event(1300, REFRESH); event(1350, WATCH); event(1400, SECTORS);
        snapshot_at(1450, SECTOR_READY, 0, 0, "东方财富");
        event(1550, WATCH); event(1600, SECTORS); event(1601, SAVE_BAR);
        snapshot_at(4502, SECTOR_READY, 0, 0, "东方财富"); /* Obsolete manual response did not replace fresh RAM. */
        event(4800, WATCH);
        expect_http(TENCENT, 4800, 90, 200);
        expect_http(TENCENT, 5800, 90, 200);
        stop_at = 6799;
    } else if (!strcmp(name, "sector-exit")) {
        /* Cold request returns after leaving. The next visit is allowed one new request. */
        expect_http(SECTOR, 0, 2800, 200);
        event(200, WATCH); event(210, SAVE_BAR);
        expect_http(TENCENT, 2800, 70, 200);
        snapshot_at(2900, SECTOR_WAITING, 0, -1, "报价滞后");
        event(3100, SECTORS); event(3200, SETTINGS); event(3300, SECTORS);
        expect_http(SECTOR, 4000, 100, 200);
        snapshot_at(4101, SECTOR_READY, 4, 4, "东方财富");
        stop_at = 8000;
    } else if (!strcmp(name, "sector-lunch")) {
        wall_start = midnight + 11 * 3600 + 29 * 60 + 58;
        expect_http(SECTOR, 0, 100, 200);
        snapshot_at(1001, SECTOR_READY, 0, 0, "东方财富");
        snapshot_at(2001, SECTOR_CACHED, 0, 0, "上次快照");
        event(2500, SETTINGS); event(2700, SECTORS); event(30000, SETTINGS); event(84000, SECTORS);
        snapshot_at(84001, SECTOR_CACHED, 0, 0, "上次快照");
        expect_http(SECTOR, 5402000, 100, 200); /* The afternoon starts at 13:00. */
        snapshot_at(5402101, SECTOR_READY, 5402, 5402, "东方财富");
        expect_http(SECTOR, 5462100, 40, 200);
        stop_at = 5462500;
    } else if (!strcmp(name, "sector-close")) {
        wall_start = midnight + 15 * 3600 + 29 * 60 + 58;
        expect_http(SECTOR, 0, 80, 200);
        snapshot_at(100, SECTOR_CACHED, 0, 0, "上次快照");
        event(300, SETTINGS); event(500, SECTORS);
        event(9000, REFRESH);
        expect_http(SECTOR, 9000, 100, 200);
        snapshot_at(9101, SECTOR_CACHED, 9, 9, "上次快照");
        stop_at = 220000;
    } else if (!strcmp(name, "sector-holiday")) {
        wall_start += 3 * 86400;
        expect_http(SECTOR, 0, 100, 503);
        snapshot_at(101, SECTOR_UNAVAILABLE, 0, -1, "板块暂缺");
        event(2500, SETTINGS); event(2900, SECTORS);
        event(60000, REFRESH);
        expect_http(SECTOR, 60000, 100, 200)->stamp_offset = -86400;
        snapshot_at(60001, SECTOR_WAITING, 0, -1, "更新中");
        snapshot_at(60101, SECTOR_CACHED, 60 - 86400, 60, "上次快照");
        stop_at = 300000;
    } else if (!strcmp(name, "sector-backoff")) {
        expect_http(SECTOR, 0, 100, 200);
        event(1500, REFRESH);
        expect_http(SECTOR, 1500, 100, 503);
        snapshot_at(1601, SECTOR_CACHED, 0, 0, "上次快照");
        event(2500, SETTINGS); event(2900, SECTORS);
        snapshot_at(3001, SECTOR_CACHED, 0, 0, "上次快照");
        expect_http(SECTOR, 6600, 100, 200)->payload = "{\"rc\":-1,\"data\":null}";
        expect_http(SECTOR, 16700, 100, 200)->payload = "{\"rc\":0,\"data\":{\"total\":0,\"diff\":[]}}";
        snapshot_at(16801, SECTOR_CACHED, 0, 0, "上次快照");
        expect_http(SECTOR, 46800, 100, 200)->payload = "{\"rc\":0,";
        expect_http(SECTOR, 106900, 100, 200)->stamp_offset = -200; /* Entire batch older. */
        snapshot_at(107001, SECTOR_CACHED, 0, 0, "上次快照");
        expect_http(SECTOR, 167000, 100, 200)->second_offset = -200; /* Only the lower-ranked code regresses. */
        snapshot_at(167101, SECTOR_CACHED, 0, 0, "上次快照");
        expect_http(SECTOR, 227100, 100, 200);
        snapshot_at(227201, SECTOR_READY, 227, 227, "东方财富");
        stop_at = 230000;
    } else if (!strcmp(name, "sector-idle")) {
        online = false;
        snapshot_at(10, SECTOR_UNAVAILABLE, 0, -1, "板块暂缺");
        event(1500, ONLINE);
        expect_http(SECTOR, 2000, 400, 200);
        event(2150, OFFLINE);
        snapshot_at(2450, SECTOR_UNAVAILABLE, 0, -1, "板块暂缺");
        event(2600, SECTOR_SLEEP); event(2700, REFRESH); event(5000, ONLINE); event(7000, SECTORS);
        expect_http(SECTOR, 7400, 100, 200);
        snapshot_at(7501, SECTOR_READY, 7, 7, "东方财富");
        event(8000, OFFLINE);
        snapshot_at(8001, SECTOR_CACHED, 7, 7, "上次快照");
        event(9000, SECTOR_SLEEP); event(10500, REFRESH); event(11000, ONLINE);
        event(73000, SECTORS);
        expect_http(SECTOR, 73000, 80, 200);
        event(73500, WATCH_WITH_SECTORS);
        expect_http(TENCENT, 73500, 80, 200);
        expect_http(TENCENT, 74500, 80, 200);
        stop_at = 75499;
    } else {
        assert(!strcmp(name, "sector-http"));
        expect_http(SECTOR, 0, 100, 200)->framing = CHUNKED;
        snapshot_at(101, SECTOR_READY, 0, 0, "东方财富");
        event(1500, REFRESH);
        expect_http(SECTOR, 1500, 100, 200)->framing = DECLARED_TOO_LARGE;
        snapshot_at(1601, SECTOR_CACHED, 0, 0, "上次快照");
        event(3000, REFRESH);
        expect_http(SECTOR, 3000, 100, 200)->framing = CHUNK_TOO_LARGE;
        snapshot_at(3101, SECTOR_CACHED, 0, 0, "上次快照");
        event(4500, REFRESH);
        expect_http(SECTOR, 4500, 100, 200)->framing = INCOMPLETE;
        snapshot_at(4601, SECTOR_CACHED, 0, 0, "上次快照");
        event(6000, REFRESH);
        expect_http(SECTOR, 6000, 5001, 200); /* Expired total HTTPS budget. */
        snapshot_at(11002, SECTOR_CACHED, 0, 0, "上次快照");
        event(12300, REFRESH);
        expect_http(SECTOR, 12300, 100, 200);
        snapshot_at(12401, SECTOR_READY, 12, 12, "东方财富");
        stop_at = 14000;
    }
}

static request_t *history(int at, int duration, const char *symbol, int date, int rows)
{
    request_t *r = expect_http(!strcmp(symbol, "sh000001") ? INDEX_CHART : MINUTE, at, duration, 200);
    strcpy(r->minute_symbol, symbol);
    r->minute_date = date;
    r->minute_rows = rows;
    r->payload = NULL;
    return r;
}

static void spark_at(int at, const char *symbol, time_t day, int rows, uint32_t gen)
{
    event(at, CHECK_SPARK);
    event_t *e = &events[event_count - 1];
    e->saved_symbol = symbol;
    e->count = rows;
    e->day = day;
    e->generation = gen;
}

static void visible_at(int at, int first, int count, bool reverse)
{
    event(at, VISIBLE);
    events[event_count - 1].first = first;
    events[event_count - 1].count = count;
    events[event_count - 1].reverse = reverse;
}

static void wall_at(int at, time_t wall)
{
    event(at, SET_WALL);
    events[event_count - 1].day = wall;
}

static void spark_scenario(const char *name)
{
    const char *etf = "sh510300";
    wall_start = midnight + 16 * 3600;
    config.refresh_sec = 30;
    dash_data_view(PAGE_WATCH, NULL, PERIOD_MINUTE, true, false);
    show_watch_range(0, 1, false);
    if (!strcmp(name, "spark-cold")) {
        expect_http(TENCENT, 0, 40, 200)->quote_stamp = "20261202150100";
        history(40, 80, etf, 20261202, 242);
        spark_at(50, etf, 0, 0, 0); /* One close quote with OHLC cannot make a line. */
        spark_at(121, etf, midnight, 242, 1);
        event(2000, DETAIL);
        expect_http(TENCENT, 2000, 40, 200)->quote_stamp = "20261202153100";
        event(3000, OFFLINE); event(5000, WATCH);
        spark_at(5001, etf, midnight, 242, 1);
        status_at(5010, "离线快照");
        stop_at = 90000;
    } else if (!strcmp(name, "spark-index")) {
        config.watch[0] = dash_indices[0];
        dash_data_view(PAGE_MARKET, NULL, PERIOD_MINUTE, true, false);
        expect_http(INDEX_QUOTES, 0, 40, 200);
        history(40, 20, dash_indices[0].symbol, 20261202, 242);
        spark_at(61, dash_indices[0].symbol, midnight, 242, 1);
        event(1000, OFFLINE); event(1400, WATCH);
        visible_at(1400, 0, 1, false);
        spark_at(1420, dash_indices[0].symbol, midnight, 242, 1);
        stop_at = 40000;
    } else if (!strcmp(name, "spark-weekend")) {
        wall_start += 3 * 86400; /* Saturday, with only Wednesday's RAM quote. */
        quotes[0] = (quote_t){.symbol = "sh510300", .asof = midnight + 15 * 3600, .price = 4};
        history(0, 80, etf, 20261204, 242)->framing = CHUNKED;
        spark_at(81, etf, midnight + 2 * 86400, 242, 1);
        status_at(101, "休市快照");
        event(3000, REFRESH);
        expect_http(TENCENT, 3000, 40, 200)->quote_stamp = "20261202150000";
        event(5000, SETTINGS); event(5500, WATCH);
        spark_at(5600, etf, midnight + 2 * 86400, 242, 1);
        stop_at = 180000;
    } else if (!strcmp(name, "spark-invalid")) {
        expect_http(TENCENT, 0, 40, 200)->quote_stamp = "20261202150500";
        history(40, 20, etf, 20261201, 242); /* Stale history received today. */
        visible_at(1000, 0, 0, false); visible_at(1200, 0, 1, false);
        history(60060, 20, etf, 20261203, 242); /* Future day. */
        history(360080, 20, etf, 20261202, 1); /* One authentic minute has no shape. */
        spark_at(400000, etf, 0, 0, 0);
        stop_at = 1200000;
    } else if (!strcmp(name, "spark-final")) {
        wall_start = midnight + 15 * 3600 + 30;
        expect_http(TENCENT, 0, 40, 200)->quote_stamp = "20261202150000";
        history(40, 20, etf, 20261202, 241); /* Feed still ends at 14:59. */
        spark_at(61, etf, midnight, 241, 1);
        history(60060, 20, etf, 20261202, 241);
        spark_at(60081, etf, midnight, 241, 1); /* Same real rows, no redraw. */
        history(180080, 20, etf, 20261202, 242);
        spark_at(180101, etf, midnight, 242, 2);
        stop_at = 500000;
    } else if (!strcmp(name, "spark-extended")) {
        wall_start = midnight + 15 * 3600 + 15 * 60;
        expect_http(TENCENT, 0, 40, 200)->quote_stamp = "20261202150500";
        history(40, 20, etf, 20261202, 252);
        spark_at(61, etf, midnight, 252, 1);
        wall_at(8000, midnight + 15 * 3600 + 31 * 60);
        expect_http(TENCENT, 8000, 40, 200)->quote_stamp = "20261202153000";
        history(8040, 20, etf, 20261202, 268);
        spark_at(8061, etf, midnight, 268, 2);
        stop_at = 180000;
    } else if (!strcmp(name, "spark-days")) {
        wall_start = midnight + 14 * 3600 + 59 * 60;
        expect_http(TENCENT, 0, 20, 200)->quote_stamp = "20261202145900";
        history(20, 20, etf, 20261202, 180);
        spark_at(41, etf, midnight, 180, 1);
        wall_at(2000, midnight + 16 * 3600);
        expect_http(TENCENT, 2000, 20, 200)->quote_stamp = "20261202150000";
        history(5040, 20, etf, 20261202, 242); /* Morning/intraday validation gets one close pass. */
        spark_at(5061, etf, midnight, 242, 2);
        wall_at(10000, midnight + 86400 + 9 * 3600 + 29 * 60);
        expect_http(TENCENT, 10000, 20, 200)->quote_stamp = "20261202150000";
        spark_at(10021, etf, midnight, 242, 2);
        wall_at(12000, midnight + 86400 + 9 * 3600 + 32 * 60);
        expect_http(TENCENT, 12000, 20, 200)->quote_stamp = "20261202150000";
        history(12020, 20, etf, 20261203, 3);
        spark_at(12001, etf, 0, 0, 3); /* Before the new quote completes: yesterday is invalid. */
        spark_at(12041, etf, midnight + 86400, 3, 4);
        stop_at = 40000;
    } else if (!strcmp(name, "spark-visible")) {
        const security_t *all[DASH_QUOTES_MAX];
        full_universe(all);
        show_watch_range(0, config.count, false); /* Only the first eight may reach the minute service. */
        expect_list(TENCENT, 0, all + 3, config.count);
        history(40, 100, all[3]->symbol, 20261202, 242);
        visible_at(60, 0, 8, true); /* Keep row 0 in flight and prioritize the latest row order. */
        for (int i = 0; i < 7; ++i) history(5140 + i * 5040, 40, all[3 + 7 - i]->symbol, 20261202, 242);
        spark_at(36000, all[3 + 8]->symbol, 0, 0, 8);
        int last_two = config.count - 2;
        visible_at(42000, last_two, 2, false);
        history(42000, 40, config.watch[last_two].symbol, 20261202, 242);
        history(47040, 40, config.watch[last_two + 1].symbol, 20261202, 242);
        visible_at(49500, 0, 8, false); /* Includes compact histories evicted from the full chart cache. */
        spark_at(49501, all[3]->symbol, midnight, 242, 10);
        stop_at = 59999;
    } else if (!strcmp(name, "spark-cancel")) {
        expect_http(TENCENT, 0, 40, 200)->quote_stamp = "20261202150000";
        history(40, 300, etf, 20261202, 242);
        visible_at(100, 0, 0, false); visible_at(120, 0, 1, false);
        spark_at(400, etf, 0, 0, 0); /* The removed-then-reinserted symbol has a new membership. */
        history(5340, 300, etf, 20261202, 242);
        event(5400, DETAIL); /* Deliberately leave the watch viewport set. */
        expect_http(TENCENT, 5640, 40, 200)->quote_stamp = "20261202153100";
        history(5680, 40, etf, 20261202, 242);
        spark_at(5650, etf, 0, 0, 0);
        spark_at(5730, etf, midnight, 242, 1); /* Only the foreground result published. */
        event(8000, WATCH);
        expect_http(TENCENT, 8000, 40, 200)->quote_stamp = "20261202150000";
        event(9000, SLEEP); event(10000, REFRESH);
        stop_at = 30000;
    } else if (!strcmp(name, "spark-manual")) {
        expect_http(TENCENT, 0, 40, 200)->quote_stamp = "20261202150000";
        history(40, 300, etf, 20261202, 242);
        status_at(60, "腾讯");
        event(100, REFRESH); event(150, REFRESH);
        expect_http(TENCENT, 1240, 40, 200)->quote_stamp = "20261202150000";
        spark_at(1300, etf, 0, 0, 0);
        history(5340, 100, etf, 20261202, 242);
        spark_at(5441, etf, midnight, 242, 1);
        stop_at = 40000;
    } else if (!strcmp(name, "spark-cadence")) {
        wall_start = midnight + 10 * 3600;
        config.refresh_sec = 1;
        for (int i = 0; i <= 12; ++i) {
            expect_http(TENCENT, i * 1000, 80, 200);
            if (!i) history(80, 3000, etf, 20261202, 31)->timeout_limit = 820;
        }
        spark_at(12900, etf, 0, 0, 0); /* Even a slow minute service leaves all 1 s quotes on time. */
        stop_at = 12999;
    } else if (!strcmp(name, "spark-revision")) {
        expect_http(TENCENT, 0, 40, 200)->quote_stamp = "20261202150000";
        history(40, 400, etf, 20261202, 242);
        event(100, REMOVE_WATCH); /* Old viewport remains while the LAN changes the list. */
        spark_at(500, etf, 0, 0, 0);
        status_at(501, "自选为空");
        stop_at = 20000;
    } else {
        assert(!strcmp(name, "spark-offline"));
        online = false;
        wall_start += 3 * 86400;
        event(1500, ONLINE);
        history(2000, 200, etf, 20261204, 242);
        event(2050, OFFLINE);
        spark_at(2250, etf, 0, 0, 0);
        event(3000, SLEEP); event(4000, ONLINE); event(5000, REFRESH);
        event(10000, WAKE);
        history(10000, 100, etf, 20261204, 242);
        spark_at(10101, etf, midnight + 2 * 86400, 242, 1);
        event(11000, OFFLINE);
        spark_at(12000, etf, midnight + 2 * 86400, 242, 1);
        stop_at = 30000;
    }
}

static void scenario(const char *name)
{
    wall_start = midnight + 10 * 3600;
    if (!strncmp(name, "spark-", 6)) { spark_scenario(name); return; }
    if (!strncmp(name, "sector-", 7)) { sector_scenario(name); return; }
    if (!strncmp(name, "portfolio-", 10)) { portfolio_scenario(name); return; }
    dash_data_view(PAGE_WATCH, NULL, PERIOD_MINUTE, true, false);
    if (atoi(name)) { cadence(atoi(name)); return; }
    if (!strcmp(name, "slow-quote")) {
        event(100, REFRESH); event(500, REFRESH); event(3101, REFRESH); event(3300, REFRESH);
        expect_http(TENCENT, 0, 3100, 200);
        expect_http(TENCENT, 4100, 1000, 200);
        expect_http(TENCENT, 6100, 137, 200);
        expect_http(TENCENT, 7100, 137, 200);
        stop_at = 8099;
    } else if (!strcmp(name, "slow-chart")) {
        dash_data_view(PAGE_DETAIL, &config.watch[0], PERIOD_MINUTE, true, false);
        expect_http(TENCENT, 0, 120, 200);
        expect_http(MINUTE, 120, 3500, 200);
        expect_http(TENCENT, 3621, 120, 200); /* One scheduler tick after the chart releases the worker. */
        expect_http(TENCENT, 4621, 120, 200);
        stop_at = 5600;
    } else if (!strcmp(name, "manual")) {
        config.refresh_sec = 3;
        dash_data_view(PAGE_DETAIL, &config.watch[0], PERIOD_MINUTE, true, false);
        event(300, REFRESH); event(301, REFRESH); event(700, REFRESH); event(1335, REFRESH); event(1405, REFRESH);
        expect_http(TENCENT, 0, 130, 200);
        expect_http(MINUTE, 130, 70, 200);
        expect_http(TENCENT, 1330, 50, 200); /* Independent completion guards. */
        expect_http(MINUTE, 1400, 40, 200);
        expect_http(TENCENT, 4330, 50, 200);
        stop_at = 4500;
    } else if (!strcmp(name, "view")) {
        dash_data_view(PAGE_DETAIL, &config.watch[0], PERIOD_MINUTE, true, false);
        event(100, WATCH); event(120, REFRESH); event(500, SETTINGS); event(550, DETAIL);
        event(600, WATCH); event(700, REFRESH); event(750, REFRESH); event(1210, SETTINGS); event(16120, WATCH);
        cleanup_ms = 180;
        expect_http(TENCENT, 0, 450, 200); /* Changing view in flight cancels the old detail chart. */
        expect_http(MINUTE, 550, 80, 200); /* Revisiting the uncached detail can fetch its chart. */
        expect_http(TENCENT, 1000, 100, 200);
        expect_http(TENCENT, 16300, 100, 200); /* The idle connection closes before this batch starts. */
        expect_http(TENCENT, 17300, 100, 200);
        stop_at = 18299;
    } else if (!strcmp(name, "switch-interval")) {
        config.refresh_sec = 30;
        event(50, SELECT_ONE_SECOND); /* Revision changes while the old batch is busy. */
        expect_http(TENCENT, 0, 100, 200);
        expect_http(TENCENT, 1300, 90, 200);
        expect_http(TENCENT, 2300, 90, 200);
        stop_at = 3299;
    } else if (!strcmp(name, "minute") || !strcmp(name, "day")) {
        chart_cadence(!strcmp(name, "minute"));
    } else if (!strcmp(name, "backoff")) {
        config.source_mode = SOURCE_TENCENT;
        expect_http(TENCENT, 0, 180, 503);
        expect_http(TENCENT, 5180, 120, 503);
        expect_http(TENCENT, 15300, 80, 503);
        expect_http(TENCENT, 45380, 20, 503);
        expect_http(TENCENT, 105400, 250, 200);
        expect_http(TENCENT, 106400, 100, 200);
        stop_at = 107399;
    } else if (!strcmp(name, "failover")) {
        config.refresh_sec = 30;
        expect_http(TENCENT, 0, 120, 503);
        expect_http(TENCENT, 5120, 120, 503);
        expect_http(TENCENT, 15240, 120, 503);
        expect_http(SINA, 15360, 120, 200);
        for (int i = 1; i < 10; ++i) expect_http(SINA, 15480 + i * 30000, 0, 200);
        expect_http(TENCENT, 315480, 75, 200);
        expect_http(SINA, 315555, 25, 200);
        expect_http(TENCENT, 345580, 100, 200);
        expect_http(TENCENT, 375680, 100, 200);
        stop_at = 376000;
    } else if (!strcmp(name, "lunch")) {
        wall_start = midnight + 11 * 3600 + 29 * 60 + 58;
        expect_http(TENCENT, 0, 80, 200);
        expect_http(TENCENT, 1000, 80, 200);
        expect_http(TENCENT, 2000, 100, 200); /* Morning close, then the first afternoon snapshot. */
        expect_http(TENCENT, 5402100, 80, 200);
        expect_http(TENCENT, 5403100, 80, 200);
        stop_at = 5404000;
    } else if (!strcmp(name, "auction")) {
        wall_start = midnight + 9 * 3600 + 15 * 60;
        expect_http(TENCENT, 0, 137, 200);
        expect_http(TENCENT, 10137, 137, 200);
        stop_at = 20273;
    } else if (!strcmp(name, "after-hours")) {
        wall_start = midnight + 15 * 3600 + 6 * 60;
        dash_data_view(PAGE_DETAIL, &config.watch[0], PERIOD_MINUTE, true, false);
        expect_http(TENCENT, 0, 100, 200);
        expect_http(MINUTE, 100, 80, 200);
        expect_http(TENCENT, 30100, 100, 200);
        stop_at = 60000;
    } else if (!strcmp(name, "close-recheck")) {
        wall_start = midnight + 15 * 3600 + 2 * 60; /* The returned morning quote predates the close. */
        expect_http(TENCENT, 0, 100, 200);
        expect_http(TENCENT, 60100, 80, 200);
        expect_http(TENCENT, 180180, 100, 200);
        stop_at = 365000;
    } else if (!strcmp(name, "holiday")) {
        wall_start += 3 * 86400; /* Saturday. */
        event(10000, REFRESH); event(10300, REFRESH); event(10400, REFRESH);
        expect_http(TENCENT, 10000, 100, 200);
        expect_http(TENCENT, 11300, 100, 200);
        stop_at = 30000;
    } else {
        assert(!strcmp(name, "idle"));
        online = false;
        event(1900, ONLINE); /* No task notification for a network state change. */
        event(2300, SETTINGS); event(5300, WATCH); event(5700, SLEEP); event(6800, REFRESH); event(12000, WAKE);
        expect_http(TENCENT, 2000, 100, 200);
        expect_http(TENCENT, 5300, 100, 200);
        expect_http(TENCENT, 12000, 100, 200);
        stop_at = 12999;
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strncmp(argv[1], "batch-63-", 9)) {
        assert(!strcmp(argv[1], "batch-63-tencent") || !strcmp(argv[1], "batch-63-sina"));
        full_batch(!strcmp(argv[1], "batch-63-sina"));
        return 0;
    }
    scenario(argv[1]);
    dash_data_start();
    assert(worker_entry && stop_at > 0);
    if (!setjmp(stopped)) worker_entry(NULL);
    assert(!http.in_flight && !saved_bar && next_request == request_count && next_event == event_count);
    if (!strcmp(argv[1], "sector-switch")) assert(host_switches >= 2);
    if (!strcmp(argv[1], "sector-close")) assert(same_host_reuses == 1);
    if (!strcmp(argv[1], "portfolio-capacity")) {
        assert(quote_writes == DASH_QUOTES_MAX);
        for (size_t i = 0; i < 3; ++i) assert(find_quote(quotes, dash_indices[i].symbol));
        for (size_t i = 0; i < config.count; ++i) assert(find_quote(quotes, config.watch[i].symbol));
        for (size_t i = 0; i < portfolio.count; ++i) assert(find_quote(quotes, portfolio.items[i].security.symbol));
    }
    return 0;
}
