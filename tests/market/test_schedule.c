#include "market_parse.h"
#include "worker_host.h"
#include "freertos/FreeRTOS.h"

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
static dash_config_t config = {.refresh_sec = 1, .count = 1, .watch = {{"sh510300", "ETF", ASSET_ETF}}};
const security_t dash_indices[3] = {{"sh000001", "SH", ASSET_INDEX}, {"sz399001", "SZ", ASSET_INDEX},
                                    {"sz399006", "CYB", ASSET_INDEX}};
static quote_t latest;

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
    const char *payload;
    int stamp_offset, second_offset;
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

typedef enum { REFRESH, WATCH, DETAIL, SETTINGS, SLEEP, WAKE, ONLINE, SELECT_ONE_SECOND,
               SECTORS, INDICES, SECTOR_SLEEP, OFFLINE, WATCH_WITH_SECTORS, CHECK_SECTOR, SAVE_BAR } action_t;
typedef struct {
    int at;
    action_t action;
    sector_state_t state;
    int source_second, fetched_second;
    const char *bar;
} event_t;
static event_t events[48];
static const char *saved_bar;
static unsigned event_count, next_event;

static void event(int at, action_t action)
{
    assert(event_count < sizeof(events) / sizeof(events[0]) && (!event_count || events[event_count - 1].at <= at));
    events[event_count++] = (event_t){.at = at, .action = action};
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

static void advance_to(int until, bool interruptible)
{
    while (next_event < event_count && events[next_event].at <= until) {
        event_t e = events[next_event++];
        assert(e.at >= elapsed);
        elapsed = e.at;
        switch (e.action) {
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

void dash_config_get(dash_config_t *out) { *out = config; }
void dash_network_status(network_status_t *out) { *out = (network_status_t){.online = online}; }
bool dash_quote_get(const char *symbol, quote_t *out)
{
    if (strcmp(symbol, latest.symbol)) return false;
    *out = latest;
    return true;
}
void dash_quote_put(const quote_t *q) { latest = *q; }
void dash_quotes_checkpoint(void) { advance_to(elapsed + checkpoint_ms, false); }

static struct fake_http {
    feed_t feed;
    const request_t *reply;
    const char *payload;
    size_t pos;
    bool in_flight, referer_set;
    char host[48];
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
    client->referer_set = false;
    if (!strcmp(url, eastmoney)) client->feed = SECTOR;
    else if (!strcmp(url, "https://qt.gtimg.cn/q=sh000001,sz399001,sz399006")) client->feed = INDEX_QUOTES;
    else if (!strcmp(url, "https://web.ifzq.gtimg.cn/appstock/app/minute/query?code=sh000001")) client->feed = INDEX_CHART;
    else {
        assert(strstr(url, "sh510300"));
        if (!strcmp(host, "qt.gtimg.cn")) client->feed = TENCENT;
        else if (!strcmp(host, "hq.sinajs.cn")) client->feed = SINA;
        else if (strstr(url, "/minute/")) client->feed = MINUTE;
        else { assert(strstr(url, "/fqkline/") && strstr(url, ",day,")); client->feed = DAY; }
    }
    return ESP_OK;
}
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    assert(cfg->crt_bundle_attach == esp_crt_bundle_attach && cfg->transport_type == HTTP_TRANSPORT_OVER_SSL &&
           cfg->disable_auto_redirect && cfg->timeout_ms == 5000 && !http.host[0]);
    esp_http_client_set_url(&http, cfg->url);
    return &http;
}
esp_err_t esp_http_client_set_header(esp_http_client_handle_t client, const char *key, const char *value)
{
    const char *want = client->feed == SECTOR ? "https://quote.eastmoney.com/" :
                       client->feed == SINA ? "https://finance.sina.com.cn/" : "https://gu.qq.com/";
    assert(!strcmp(key, "Referer") && !strcmp(value, want));
    client->referer_set = true;
    return ESP_OK;
}
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t client, int ms)
{
    assert(client && ms > 0 && ms <= 5000);
    return ESP_OK;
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
    if (!r->payload) {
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

static void scenario(const char *name)
{
    wall_start = midnight + 10 * 3600;
    if (!strncmp(name, "sector-", 7)) { sector_scenario(name); return; }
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
    scenario(argv[1]);
    dash_data_start();
    assert(worker_entry && stop_at > 0);
    if (!setjmp(stopped)) worker_entry(NULL);
    assert(!http.in_flight && !saved_bar && next_request == request_count && next_event == event_count);
    if (!strcmp(argv[1], "sector-switch")) assert(host_switches >= 2);
    if (!strcmp(argv[1], "sector-close")) assert(same_host_reuses == 1);
    return 0;
}
