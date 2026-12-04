#include "network.h"
#include "calendar.h"
#include "lookup.h"
#include "portfolio_summary.h"
#include "refresh.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "lwip/sockets.h"

extern const char portal_html[] asm("_binary_portal_html_start");
extern const unsigned char portal_gz[] asm("_binary_portal_html_gz_start");
extern const unsigned char portal_gz_end[] asm("_binary_portal_html_gz_end");
static esp_netif_t *station, *access_point;
static char bearer[33];    /* 160 random bits, never used in URLs, cookies or HTML */
static int pair_failures;
static int64_t next_pair;
/* Each CAS request can contain two entire lists. A name byte can occupy six bytes
 * as a JSON Unicode escape. The remaining space covers row keys, numbers and settings. */
enum {
    NAME_JSON_MAX = 6 * (DASH_NAME_LEN - 1),
    WATCH_ROW_FIELDS = 48, POSITION_ROW_FIELDS = 128,
    CONFIG_BODY_MAX = 512 + 2 * DASH_WATCH_MAX * (WATCH_ROW_FIELDS + NAME_JSON_MAX),
    PORTFOLIO_BODY_MAX = 512 + 2 * DASH_POS_MAX * (POSITION_ROW_FIELDS + NAME_JSON_MAX),
    LIST_BODY_MAX = CONFIG_BODY_MAX > PORTFOLIO_BODY_MAX ? CONFIG_BODY_MAX : PORTFOLIO_BODY_MAX,
};
typedef union { dash_config_t config; dash_portfolio_t portfolio; } list_snapshot_t;
/* One HTTPD task processes requests serially. After parsing, cJSON owns its strings.
 * The receive buffer can then stage a write, and finally hold the serialized response. */
static struct {
    list_snapshot_t current;
    union { list_snapshot_t next; char json[LIST_BODY_MAX + 1]; };
} *lists;
/* Only the HTTPD task owns the handoff. The public attempt identifies this
 * connection. Its separate one-time ticket never goes in a request URL. */
static struct {
    char attempt[17], receipt[17], ticket[33], origin[32];
    int64_t expires_us;
} handoff;

static bool handoff_active(void)
{
    if (!handoff.ticket[0]) return false;
    if (esp_timer_get_time() < handoff.expires_us) return true;
    network_wipe(&handoff, sizeof(handoff));
    return false;
}

static uint32_t ipv4(const struct sockaddr_storage *addr)
{
    if (addr->ss_family == AF_INET) return ((const struct sockaddr_in *)addr)->sin_addr.s_addr;
#if CONFIG_LWIP_IPV6
    if (addr->ss_family == AF_INET6) {
        const struct in6_addr *ip = &((const struct sockaddr_in6 *)addr)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(ip)) {
            uint32_t v4;
            memcpy(&v4, ip->s6_addr + 12, sizeof(v4));
            return v4;
        }
    }
#endif
    return 0;
}

/* Accept only the local interface's IP or our own station hostname, with a
 * directly attached IPv4 peer. Other browser origins cannot alias this API. */
static esp_netif_t *local_interface(httpd_req_t *req)
{
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    int fd = httpd_req_to_sockfd(req);
    if (getsockname(fd, (struct sockaddr *)&addr, &len)) return NULL;
    uint32_t local = ipv4(&addr);
    len = sizeof(addr);
    if (getpeername(fd, (struct sockaddr *)&addr, &len)) return NULL;
    uint32_t peer = ipv4(&addr);
    char host[64];
    if (!local || !peer || httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) return NULL;
    char *port = strchr(host, ':');
    if (port && strcmp(port, ":80")) return NULL;
    if (port) *port = 0;
    size_t len_host = strlen(host);
    if (len_host && host[len_host - 1] == '.') host[len_host - 1] = 0;
    esp_netif_t *nets[] = {station, access_point};
    for (unsigned i = 0; i < 2; ++i) {
        esp_netif_ip_info_t info;
        if (!esp_netif_is_netif_up(nets[i]) || esp_netif_get_ip_info(nets[i], &info) != ESP_OK ||
            info.ip.addr != local || !info.netmask.addr || ((peer ^ local) & info.netmask.addr)) continue;
        char expected[16];
        snprintf(expected, sizeof(expected), IPSTR, IP2STR(&info.ip));
        if (!strcmp(host, expected) || (nets[i] == station && host[0] && !strcasecmp(host, network_lan_host()))) return nets[i];
    }
    return NULL;
}

static esp_err_t error(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, message);
    /* Close rather than letting HTTPD drain an unread oversized/unauthorized body. */
    return ESP_FAIL;
}

static esp_err_t prepare_lists(httpd_req_t *req)
{
    if (!lists) lists = heap_caps_malloc(sizeof(*lists), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return lists ? ESP_OK : error(req, "503 Service Unavailable", "内存不足，请重试");
}

static esp_err_t send_json(httpd_req_t *req, cJSON *json)
{
    char *text = json ? cJSON_PrintUnformatted(json) : NULL;
    cJSON_Delete(json);
    if (!text) return error(req, "503 Service Unavailable", "内存不足，请重试");
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, text);
    network_wipe(text, strlen(text));
    cJSON_free(text);
    return err;
}

static bool equal_secret(const char *a, const char *b, size_t length)
{
    if (strlen(a) != length || strlen(b) != length) return false;
    unsigned diff = 0;
    for (size_t i = 0; i < length; ++i) diff |= (unsigned char)a[i] ^ (unsigned char)b[i];
    return diff == 0;
}

static bool authorized(httpd_req_t *req)
{
    char value[sizeof(bearer)] = "";
    bool ok = httpd_req_get_hdr_value_str(req, "X-Dashboard-Token", value, sizeof(value)) == ESP_OK &&
              equal_secret(value, bearer, sizeof(bearer) - 1);
    network_wipe(value, sizeof(value));
    return ok;
}

/* Bound cJSON recursion and allocations before parsing. Config and credential APIs
 * use C strings, so literal and JSON-escaped NULs must also be rejected. */
static bool bounded_json(const char *body, size_t len)
{
    /* Count containers and commas. A six-field position uses seven of these per row. */
    const unsigned token_limit = 32 + 2 * (DASH_POS_MAX * 7 > DASH_WATCH_MAX * 4 ? DASH_POS_MAX * 7 : DASH_WATCH_MAX * 4);
    unsigned depth = 0, tokens = 0;
    bool string = false;
    for (size_t i = 0; i < len; ++i) {
        char c = body[i];
        if (!c) return false;
        if (string && c == '\\') {
            if (++i == len || !body[i] || (len - i >= 5 && !memcmp(body + i, "u0000", 5))) return false;
        } else if (c == '"') string = !string;
        else if (string && (unsigned char)c < 32) return false;
        else if (!string && (c == '{' || c == '[')) { if (++depth > 6) return false; ++tokens; }
        else if (!string && (c == '}' || c == ']')) { if (!depth) return false; --depth; }
        else if (!string && c == ',') ++tokens;
        if (tokens > token_limit) return false;
    }
    return depth == 0 && !string;
}

static cJSON *request_json(httpd_req_t *req, size_t max_size, bool list_patch)
{
    char type[48];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strcmp(type, "application/json")) {
        error(req, "415 Unsupported Media Type", "需要 application/json"); return NULL;
    }
    size_t n = req->content_len;
    if (!n || n > max_size) { error(req, "413 Content Too Large", "请求长度超限"); return NULL; }
    if (list_patch && prepare_lists(req) != ESP_OK) return NULL;
    char *body = list_patch ? lists->json : malloc(n + 1);
    if (!body) { error(req, "503 Service Unavailable", "内存不足"); return NULL; }
    size_t used = 0;
    int64_t deadline = esp_timer_get_time() + 5000000;
    while (used < n && esp_timer_get_time() < deadline) {
        int got = httpd_req_recv(req, body + used, n - used);
        if (got <= 0) break;
        used += got;
    }
    body[used] = 0;
    cJSON *json = used == n && bounded_json(body, n) ? cJSON_ParseWithLengthOpts(body, n + 1, NULL, true) : NULL;
    network_wipe(body, n + 1);
    if (!list_patch) free(body);
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        error(req, used == n ? "400 Bad Request" : "408 Request Timeout", "请求不完整或格式无效");
        return NULL;
    }
    return json;
}

static bool utf8_label(const char *s, size_t limit)
{
    if (!s || !*s || strlen(s) > limit) return false;
    const unsigned char *p = (const unsigned char *)s;
    bool visible = false;
    while (*p) {
        uint32_t cp = *p++;
        unsigned more = 0;
        uint32_t floor = 0;
        if (cp >= 0xf0 && cp <= 0xf4) { more = 3; cp &= 7; floor = 0x10000; }
        else if (cp >= 0xe0 && cp <= 0xef) { more = 2; cp &= 15; floor = 0x800; }
        else if (cp >= 0xc2 && cp <= 0xdf) { more = 1; cp &= 31; floor = 0x80; }
        else if (cp >= 0x80) return false;
        while (more--) {
            if ((*p & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (*p++ & 63);
        }
        if (cp < floor || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) || cp < 32 ||
            (cp >= 0x7f && cp <= 0x9f) || (cp >= 0x200b && cp <= 0x200f) ||
            (cp >= 0x2028 && cp <= 0x202e) || (cp >= 0x2060 && cp <= 0x206f) || cp == 0xfeff) return false;
        if (cp != 32 && cp != 0xa0 && cp != 0x3000 && !(cp >= 0x2000 && cp <= 0x200a)) visible = true;
    }
    return visible;
}

static cJSON *item(const cJSON *obj, const char *key) { return cJSON_GetObjectItemCaseSensitive(obj, key); }
static const char *string(const cJSON *obj, const char *key) { return cJSON_GetStringValue(item(obj, key)); }
static bool integer(const cJSON *v, int low, int high)
{
    return cJSON_IsNumber(v) && v->valuedouble >= low && v->valuedouble <= high && v->valueint == v->valuedouble;
}

static bool int64_range(const cJSON *v, int64_t low, int64_t high)
{
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble)) return false;
    double d = v->valuedouble;
    if (d < (double)low || d > (double)high) return false;
    int64_t iv = (int64_t)d;
    return (double)iv == d && iv >= low && iv <= high;
}

static bool symbol_ok(const char *s)
{
    if (!s || strlen(s) != 8 || s[0] != 's' || (s[1] != 'h' && s[1] != 'z')) return false;
    for (int i = 2; i < 8; ++i) if (s[i] < '0' || s[i] > '9') return false;
    return true;
}

/* Compare the client's base directly with typed storage. Object key order is
 * immaterial, but row order and every field, including the timestamp, are part of CAS. */
static bool list_matches(const cJSON *rows, int count, const security_t *watch, const position_t *positions)
{
    if (!cJSON_IsArray(rows) || cJSON_GetArraySize(rows) != count) return false;
    int i = 0;
    const cJSON *row;
    cJSON_ArrayForEach(row, rows) {
        const position_t *pos = positions ? &positions[i] : NULL;
        const security_t *sec = pos ? &pos->security : &watch[i];
        const char *symbol = string(row, "symbol"), *name = string(row, "name");
        if (!cJSON_IsObject(row) || cJSON_GetArraySize(row) != (pos ? 6 : 3) ||
            !symbol || strcmp(symbol, sec->symbol) || !name || strcmp(name, sec->name) ||
            cJSON_GetNumberValue(item(row, "kind")) != sec->kind) return false;
        if (pos && (cJSON_GetNumberValue(item(row, "shares")) != (double)pos->shares ||
                    cJSON_GetNumberValue(item(row, "cost_milli")) != (double)pos->cost_milli ||
                    cJSON_GetNumberValue(item(row, "updated_at")) != (double)pos->updated_at)) return false;
        ++i;
    }
    return true;
}

static bool replace_watch(dash_config_t *cfg, const cJSON *arr)
{
    if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) > DASH_WATCH_MAX) return false;
    cfg->count = 0;
    memset(cfg->watch, 0, sizeof(cfg->watch));
    const cJSON *row;
    cJSON_ArrayForEach(row, arr) {
        const char *symbol = string(row, "symbol"), *name = string(row, "name");
        cJSON *kind = item(row, "kind");
        if (!cJSON_IsObject(row) || cJSON_GetArraySize(row) != 3 || !symbol_ok(symbol) ||
            !utf8_label(name, DASH_NAME_LEN - 1) || !integer(kind, ASSET_STOCK, ASSET_BOND)) return false;
        for (int j = 0; j < cfg->count; ++j) if (!strcmp(symbol, cfg->watch[j].symbol)) return false;
        security_t *sec = &cfg->watch[cfg->count++];
        strcpy(sec->symbol, symbol);
        strcpy(sec->name, name);
        sec->kind = kind->valueint;
    }
    return true;
}

/* Single map for serializing and validating individual fields (including each physical edge).
 * Booleans are 0/1 in this API so each field can have an integer old/new pair. */
#define SETTINGS(X) \
    X("edge", edge, EDGE_TOP, EDGE_BOTTOM) X("mode", mode, MODE_FIXED, MODE_EDGE_PAGES) \
    X("top", edge_page[EDGE_TOP], PAGE_CLOCK, PAGE_PORTFOLIO) X("left", edge_page[EDGE_LEFT], PAGE_CLOCK, PAGE_PORTFOLIO) \
    X("right", edge_page[EDGE_RIGHT], PAGE_CLOCK, PAGE_PORTFOLIO) X("refresh", refresh_sec, 0, UINT16_MAX) \
    X("sleep", sleep_sec, 0, 3600) X("brightness", brightness, 1, 100) X("green", green_up, 0, 1) \
    X("sort", sort_by_change, 0, 1) X("dim", dim_clock, 0, 1) X("power_save", power_save, POWER_SAVE_AUTO, POWER_SAVE_OFF) \
    X("source", source_mode, SOURCE_AUTO, SOURCE_SINA)

/* GET and a successful portfolio POST share this writer. Keep one bounded output
 * buffer, even at capacity, and let cJSON escape names from current or older stores. */
static esp_err_t send_snapshot(httpd_req_t *req, bool portfolio)
{
    if (prepare_lists(req) != ESP_OK) return ESP_FAIL;
    dash_config_t *cfg = &lists->current.config;
    dash_portfolio_t *pf = &lists->current.portfolio;
    if (portfolio) dash_portfolio_get(pf); else dash_config_get(cfg);
    int count = portfolio ? pf->count : cfg->count;
    const size_t capacity = sizeof(lists->json);
    char *text = lists->json;
    strcpy(text, portfolio ? "{\"items\":[" : "{\"watch\":[");
    size_t used = strlen(text);
    for (int i = 0; i < count; ++i) {
        const position_t *pos = portfolio ? &pf->items[i] : NULL;
        const security_t *sec = pos ? &pos->security : &cfg->watch[i];
        cJSON name = {.type = cJSON_String, .valuestring = (char *)sec->name};
        char quoted[NAME_JSON_MAX + 8], extra[96] = "";
        if (!cJSON_PrintPreallocated(&name, quoted, sizeof(quoted), false)) goto invalid;
        if (pos) snprintf(extra, sizeof(extra), ",\"shares\":%" PRId64 ",\"cost_milli\":%" PRId64 ",\"updated_at\":%" PRId64,
                          pos->shares, pos->cost_milli, (int64_t)pos->updated_at);
        int n = snprintf(text + used, capacity - used, "%s{\"symbol\":\"%s\",\"name\":%s,\"kind\":%d%s}",
                         i ? "," : "", sec->symbol, quoted, (int)sec->kind, extra);
        if (n < 0 || (size_t)n >= capacity - used) goto invalid;
        used += n;
    }
#define FORMAT(key, field, low, high) ",\"" key "\":%d"
#define VALUE(key, field, low, high) , (int)cfg->field
    int n = portfolio ? snprintf(text + used, capacity - used, "],\"cash_cent\":%" PRId64 ",\"privacy\":%d}", pf->cash_cent, pf->privacy_mask) :
                        snprintf(text + used, capacity - used, "]" SETTINGS(FORMAT) "}" SETTINGS(VALUE));
#undef FORMAT
#undef VALUE
    if (n < 0 || (size_t)n >= capacity - used) goto invalid;
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, text);
    network_wipe(text, used + n);
    return err;
invalid:
    network_wipe(text, capacity);
    return error(req, "500 Internal Server Error", "无法生成设备数据");
}

/* HTTPD has one handler task. Cache the ready-to-send bytes in PSRAM; other clients at the
 * same store version and session need only a version check and a bounded send from memory. */
static struct {
    valuation_version_t version;
    valuation_session_t session;
    size_t length;
    valuation_book_t book;
    char json[512 + DASH_POS_MAX * 128];
} *valuation;

/* Cents and basis points are already rounded. Avoid float formatting for ordinary amounts
 * and avoid out-of-range integer casts for very large returns on a near-zero cost basis. */
static const char *json_amount(double value, char buf[32])
{
    if (!isfinite(value)) return "null";
    if (value >= -0x1p63 && value < 0x1p63) snprintf(buf, 32, "%" PRId64, (int64_t)value);
    else snprintf(buf, 32, "%.17g", value);
    return buf;
}

static size_t format_valuation(void)
{
    const valuation_book_t *book = &valuation->book;
    const size_t capacity = sizeof(valuation->json);
    char *text = valuation->json;
    portfolio_summary_t sum;
    portfolio_summary(book, valuation->session, &sum);
    char mv[32], pnl[32], rate[32], today[32], today_rate[32], weight[32];
    int n = snprintf(text, capacity, "{\"revision\":%" PRIu32 ",\"summary\":{\"count\":%d,\"cash_cent\":%" PRId64
                     ",\"quoted\":%d,\"asof\":%" PRId64 ",\"market_value_cent\":%s,\"pnl_cent\":%s,\"pnl_bp\":%s,"
                     "\"today_pnl_cent\":%s,\"today_bp\":%s,\"today_valid\":%s,\"estimated\":%s,\"weight_bp\":%s},\"positions\":[",
                     valuation->version.portfolio, book->count, book->cash_cent, sum.quoted, (int64_t)sum.asof,
                     json_amount(sum.market_value_cent, mv), json_amount(sum.pnl_cent, pnl), json_amount(sum.pnl_bp, rate),
                     json_amount(sum.today_pnl_cent, today), json_amount(sum.today_bp, today_rate), sum.today_valid ? "true" : "false",
                     sum.estimated ? "true" : "false", json_amount(sum.weight_bp, weight));
    if (n < 0 || (size_t)n >= capacity) return 0;
    size_t used = n;
    for (int i = 0; i < book->count; ++i) {
        const valuation_row_t *r = &book->rows[i];
        n = snprintf(text + used, capacity - used, "%s{\"symbol\":\"%s\",\"shares\":%" PRId64
                     ",\"cost_milli\":%" PRId64 ",\"pnl_cent\":%s}", i ? "," : "", r->symbol, r->shares,
                     r->cost_milli, json_amount(sum.item_pnl_cent[i], pnl));
        if (n < 0 || (size_t)n >= capacity - used) return 0;
        used += n;
    }
    if (capacity - used < 3) return 0;
    memcpy(text + used, "]}", 3);
    return used + 2;
}

static esp_err_t send_summary(httpd_req_t *req)
{
    if (!valuation) {
        valuation = heap_caps_malloc(sizeof(*valuation), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!valuation) return error(req, "503 Service Unavailable", "内存不足，请重试");
        memset(valuation, 0, sizeof(*valuation));
    }
    time_t now = time(NULL);
    valuation_session_t session = valuation_session(now, dash_market_stage(now));
    bool changed = dash_valuation_read(&valuation->version, !valuation->length, &valuation->book);
    if (changed || session.day != valuation->session.day || session.preopen != valuation->session.preopen) {
        valuation->session = session;
        valuation->length = format_valuation();
        if (!valuation->length) return error(req, "500 Internal Server Error", "无法生成持仓估值");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, valuation->json, valuation->length);
}

static bool setting_value(const char *key, const cJSON *value, int low, int high)
{
    return integer(value, low, high) && (strcmp(key, "refresh") || dash_refresh_valid(value->valueint));
}

static esp_err_t edit_field(dash_config_t *cfg, const char *key, const cJSON *old, const cJSON *next)
{
    if (!strcmp(key, "watch")) {
        if (!list_matches(old, cfg->count, cfg->watch, NULL)) return ESP_ERR_INVALID_STATE;
        return replace_watch(cfg, next) ? ESP_OK : ESP_ERR_INVALID_ARG;
    }
#define PATCH(name, field, low, high) \
    if (!strcmp(key, name)) { \
        if (!setting_value(name, old, low, high) || !setting_value(name, next, low, high)) return ESP_ERR_INVALID_ARG; \
        if (old->valueint != cfg->field) return ESP_ERR_INVALID_STATE; \
        cfg->field = next->valueint; return ESP_OK; \
    }
    SETTINGS(PATCH)
#undef PATCH
    return ESP_ERR_INVALID_ARG;
}

static esp_err_t save_config(httpd_req_t *req, cJSON *body)
{
    cJSON *base = item(body, "base"), *set = item(body, "set");
    if (!cJSON_IsObject(base) || !cJSON_IsObject(set) || !set->child || cJSON_GetArraySize(body) != 2 ||
        cJSON_GetArraySize(base) != cJSON_GetArraySize(set)) return error(req, "400 Bad Request", "设置格式无效");
    dash_config_t *current = &lists->current.config, *next = &lists->next.config;
    esp_err_t result = ESP_ERR_INVALID_STATE;
    for (int attempt = 0; attempt < 3; ++attempt) {
        dash_config_get(current);
        *next = *current;
        const cJSON *v;
        result = ESP_OK;
        cJSON_ArrayForEach(v, set) {
            if (item(set, v->string) != v || !item(base, v->string)) { result = ESP_ERR_INVALID_ARG; break; }
            result = edit_field(next, v->string, item(base, v->string), v);
            if (result != ESP_OK) break;
        }
        if (result != ESP_OK) break;
        if (!memcmp(next, current, sizeof(*next))) break;
        result = dash_config_replace(current, next);
        if (result != ESP_ERR_INVALID_STATE) break;
    }
    if (result == ESP_ERR_INVALID_STATE) return error(req, "409 Conflict", "同一项已被修改，请重新读取后再保存");
    if (result == ESP_ERR_INVALID_ARG) return error(req, "400 Bad Request", "请检查市场、六位代码、名称、重复证券和设置范围");
    if (result != ESP_OK) return error(req, "503 Service Unavailable", "未能保存，请重试");
    dash_data_refresh();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{}");
}

static bool replace_portfolio_items(const dash_portfolio_t *prev, dash_portfolio_t *pf, const cJSON *arr)
{
    if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) > DASH_POS_MAX) return false;
    pf->count = 0;
    memset(pf->items, 0, sizeof(pf->items));
    time_t now = time(NULL);
    const cJSON *row;
    cJSON_ArrayForEach(row, arr) {
        const char *symbol = string(row, "symbol"), *name = string(row, "name");
        cJSON *kind = item(row, "kind"), *shares = item(row, "shares");
        cJSON *cost_milli = item(row, "cost_milli"), *updated_at = item(row, "updated_at");
        if (!cJSON_IsObject(row) || cJSON_GetArraySize(row) != (updated_at ? 6 : 5) || !symbol_ok(symbol) ||
            !utf8_label(name, DASH_NAME_LEN - 1) || !integer(kind, ASSET_STOCK, ASSET_BOND) ||
            kind->valueint == ASSET_INDEX || !int64_range(shares, 1, DASH_SHARES_MAX) ||
            !int64_range(cost_milli, DASH_COST_MIN, DASH_COST_MAX) ||
            (updated_at && !int64_range(updated_at, 0, 4102444800LL))) return false;
        for (int j = 0; j < pf->count; ++j) if (!strcmp(symbol, pf->items[j].security.symbol)) return false;
        position_t *pos = &pf->items[pf->count++];
        strcpy(pos->security.symbol, symbol);
        strcpy(pos->security.name, name);
        pos->security.kind = kind->valueint;
        pos->shares = (int64_t)shares->valuedouble;
        pos->cost_milli = (int64_t)cost_milli->valuedouble;
        /* Backups carry their original timestamp. For a normal edit, use the
         * board's clock only when the economic position actually changed. */
        if (updated_at) {
            pos->updated_at = (time_t)(int64_t)updated_at->valuedouble;
        } else {
            pos->updated_at = now >= 1704067200 ? now : 0;
            for (int k = 0; k < prev->count; ++k) {
                const position_t *old = &prev->items[k];
                if (strcmp(symbol, old->security.symbol)) continue;
                if (old->shares == pos->shares && old->cost_milli == pos->cost_milli && old->security.kind == pos->security.kind)
                    pos->updated_at = old->updated_at;
                break;
            }
        }
    }
    return true;
}

static esp_err_t edit_portfolio_field(const dash_portfolio_t *prev, dash_portfolio_t *pf,
                                      const char *key, const cJSON *old, const cJSON *next)
{
    if (!strcmp(key, "items")) {
        if (!list_matches(old, pf->count, NULL, pf->items)) return ESP_ERR_INVALID_STATE;
        return replace_portfolio_items(prev, pf, next) ? ESP_OK : ESP_ERR_INVALID_ARG;
    }
    if (!strcmp(key, "cash_cent")) {
        if (!int64_range(old, 0, DASH_CASH_MAX) || !int64_range(next, 0, DASH_CASH_MAX)) return ESP_ERR_INVALID_ARG;
        if ((int64_t)old->valuedouble != pf->cash_cent) return ESP_ERR_INVALID_STATE;
        pf->cash_cent = (int64_t)next->valuedouble;
        return ESP_OK;
    }
    if (!strcmp(key, "privacy")) {
        if (!integer(old, 0, 1) || !integer(next, 0, 1)) return ESP_ERR_INVALID_ARG;
        if ((old->valueint != 0) != pf->privacy_mask) return ESP_ERR_INVALID_STATE;
        pf->privacy_mask = next->valueint != 0;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

static esp_err_t save_portfolio(httpd_req_t *req, cJSON *body)
{
    cJSON *base = item(body, "base"), *set = item(body, "set");
    if (!cJSON_IsObject(base) || !cJSON_IsObject(set) || !set->child || cJSON_GetArraySize(body) != 2 ||
        cJSON_GetArraySize(base) != cJSON_GetArraySize(set)) return error(req, "400 Bad Request", "持仓格式无效");
    dash_portfolio_t *current = &lists->current.portfolio, *next = &lists->next.portfolio;
    bool items_changed = false;
    esp_err_t result = ESP_ERR_INVALID_STATE;
    for (int attempt = 0; attempt < 3; ++attempt) {
        dash_portfolio_get(current);
        *next = *current;
        const cJSON *v;
        result = ESP_OK;
        cJSON_ArrayForEach(v, set) {
            if (item(set, v->string) != v || !item(base, v->string)) { result = ESP_ERR_INVALID_ARG; break; }
            result = edit_portfolio_field(current, next, v->string, item(base, v->string), v);
            if (result != ESP_OK) break;
        }
        if (result != ESP_OK) break;
        if (!memcmp(next, current, sizeof(*next))) break;
        result = dash_portfolio_replace(current, next);
        if (result == ESP_OK)
            items_changed = memcmp(next->items, current->items, sizeof(next->items)) != 0;
        if (result != ESP_ERR_INVALID_STATE) break;
    }
    if (result == ESP_ERR_INVALID_STATE) return error(req, "409 Conflict", "持仓已被修改，请重新读取后再保存");
    if (result == ESP_ERR_INVALID_ARG) return error(req, "400 Bad Request", "请检查证券品种（不可为指数）、代码、数量、成本和重复项");
    if (result != ESP_OK) return error(req, "503 Service Unavailable", "未能保存持仓，请重试");
    if (items_changed) dash_data_portfolio_changed();
    return ESP_OK; /* The caller releases the parsed patch before serializing the reply. */
}

/* Copy a JSON string body, escaping the two characters that can break out of it. Names have
 * already passed utf8_label, which rejects control bytes. */
static char *json_copy(char *out, char *end, const char *s)
{
    while (*s && end - out > 2) {
        if (*s == '"' || *s == '\\') *out++ = '\\';
        *out++ = *s++;
    }
    *out = 0;
    return out;
}

/* Every open page polls this every few seconds: format it in place, no heap. */
static esp_err_t send_network(httpd_req_t *req, bool on_ap)
{
    portal_network_t link;
    network_public_status(&link);
    char text[1280], *p = text, *end = text + sizeof(text);
    int n = snprintf(p, end - p, "{\"sta\":\"%s\",\"ap\":\"%s\",\"on_ap\":%s,\"wifi_configured\":%s,\"result\":\"%s\",\"link\":\"%s\","
                    "\"lan_host\":\"%s\",\"scan_state\":\"%s\",\"scanning\":%s,\"networks\":[",
                     link.sta_ip, link.ap_ip, on_ap ? "true" : "false", link.wifi_configured ? "true" : "false",
                     link.result, link.link, network_lan_host(), link.scan_state, link.scanning ? "true" : "false");
    if (n < 0 || n >= end - p) return error(req, "500 Internal Server Error", "无法生成网络状态");
    p += n;
    bool first = true;
    for (unsigned i = 0; i < link.count; ++i) {
        if (!utf8_label(link.networks[i], 32) || end - p < 2 * 32 + 8) continue;
        if (!first) *p++ = ',';
        first = false;
        *p++ = '"';
        p = json_copy(p, end, link.networks[i]);
        *p++ = '"';
    }
    *p++ = ']';
    *p++ = '}';
    *p = 0;
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, text);
}

static esp_err_t preview(httpd_req_t *req, cJSON *body)
{
    const char *sym = string(body, "symbol");
    if (!symbol_ok(sym)) return error(req, "400 Bad Request", "请选择沪深市场并输入六位代码");
    if (prepare_lists(req) != ESP_OK) return ESP_FAIL;
    cJSON *obj = cJSON_CreateObject();
    if (obj) {
        for (int i = 0; i < 3; ++i) {
            if (!strcmp(sym, dash_indices[i].symbol)) cJSON_AddStringToObject(obj, "name", dash_indices[i].name);
        }
        dash_config_get(&lists->current.config);
        for (int i = 0; i < lists->current.config.count && !item(obj, "name"); ++i) {
            const security_t *sec = &lists->current.config.watch[i];
            if (!strcmp(sym, sec->symbol)) cJSON_AddStringToObject(obj, "name", sec->name);
        }
        if (!item(obj, "name")) {
            dash_portfolio_get(&lists->current.portfolio);
            for (int i = 0; i < lists->current.portfolio.count; ++i) {
                const security_t *sec = &lists->current.portfolio.items[i].security;
                if (!strcmp(sym, sec->symbol)) {
                    cJSON_AddStringToObject(obj, "name", sec->name);
                    break;
                }
            }
        }
        quote_t quote;
        double price = 0;
        time_t asof = 0;
        if (dash_quote_get(sym, &quote) && isfinite(quote.price) && quote.price > 0) {
            price = quote.price;
            asof = quote.asof;
        } else {
            portal_network_t net;
            network_public_status(&net);
            char hex[129] = "";
            if (net.sta_ip[0] && dash_lookup(sym, hex, &price, &asof) && hex[0])
                cJSON_AddStringToObject(obj, "name_hex", hex);
        }
        if (isfinite(price) && price > 0 && asof > 0) {
            cJSON_AddNumberToObject(obj, "price", price);
            cJSON_AddNumberToObject(obj, "asof", (double)asof);
        }
    }
    return send_json(req, obj);
}

static esp_err_t search(httpd_req_t *req, cJSON *body)
{
    static dash_search_result_t candidates; /* Keep HTTPS and response data off the same task stack. */
    network_status_t net;
    dash_network_status(&net);
    dash_search_status_t result = dash_lookup_search(string(body, "q"), net.online, &candidates);
    if (result == DASH_SEARCH_INVALID) return error(req, "400 Bad Request", "请输入证券名称、拼音或六位代码");
    if (result == DASH_SEARCH_UNAVAILABLE) return error(req, "503 Service Unavailable", "证券搜索暂不可用，可稍后重试或手动添加");
    cJSON *out = cJSON_CreateObject(), *items = cJSON_AddArrayToObject(out, "items");
    bool ok = items && cJSON_AddStringToObject(out, "source", result == DASH_SEARCH_LOCAL ? "local" : "online");
    for (size_t i = 0; ok && i < candidates.count; ++i) {
        const security_t *s = &candidates.items[i];
        cJSON *row = cJSON_CreateObject();
        ok = row && cJSON_AddStringToObject(row, "symbol", s->symbol) && cJSON_AddStringToObject(row, "name", s->name) &&
             cJSON_AddNumberToObject(row, "kind", s->kind) && cJSON_AddItemToArray(items, row);
        if (!ok) cJSON_Delete(row);
    }
    if (!ok) { cJSON_Delete(out); out = NULL; }
    return send_json(req, out);
}

static esp_err_t send_token(httpd_req_t *req)
{
    cJSON *out = cJSON_CreateObject();
    if (!cJSON_AddStringToObject(out, "token", bearer)) { cJSON_Delete(out); out = NULL; }
    return send_json(req, out);
}

static bool handoff_saved(portal_network_t *link)
{
    network_public_status(link);
    return handoff_active() && link->wifi_configured && link->sta_ip[0] && !strcmp(link->result, "saved");
}

static esp_err_t handoff_status(httpd_req_t *req, esp_netif_t *net)
{
    /* A phone may poll the former AP address just after changing networks.
     * This receipt can only read or acknowledge this attempt, never manage the board. */
    char value[sizeof(handoff.receipt)] = "";
    if (net != access_point || !handoff_active() ||
        httpd_req_get_hdr_value_str(req, "X-Handoff-Receipt", value, sizeof(value)) != ESP_OK ||
        !equal_secret(value, handoff.receipt, sizeof(handoff.receipt) - 1))
        return error(req, "403 Forbidden", "本次配网回执无效或已过期");
    portal_network_t link;
    network_public_status(&link);
    cJSON *out = cJSON_CreateObject();
    if (!cJSON_AddBoolToObject(out, "on_ap", true) || !cJSON_AddStringToObject(out, "attempt", handoff.attempt) ||
        !cJSON_AddStringToObject(out, "result", link.result) ||
        !cJSON_AddStringToObject(out, "sta", !strcmp(link.result, "saved") ? link.sta_ip : "")) {
        cJSON_Delete(out); out = NULL;
    }
    return send_json(req, out);
}

static esp_err_t handoff_probe(httpd_req_t *req, esp_netif_t *net)
{
    if (net != station) return error(req, "403 Forbidden", "请先将手机连回路由器");
    if (handoff_active()) {
        char origin[sizeof(handoff.origin)] = "";
        bool has_origin = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) == ESP_OK;
        if ((has_origin || req->method == HTTP_OPTIONS) && strcmp(origin, handoff.origin))
            return error(req, "403 Forbidden", "仅限本设备配网页确认连接");
        /* Only this credential-free status probe is readable from the AP origin. */
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", handoff.origin);
        if (req->method == HTTP_OPTIONS) {
            httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, OPTIONS");
            httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
            httpd_resp_set_status(req, "204 No Content");
            return httpd_resp_sendstr(req, "");
        }
    } else if (req->method == HTTP_OPTIONS) return error(req, "403 Forbidden", "连接交接已过期");
    portal_network_t link;
    bool ready = handoff_saved(&link) && !link.ap_ip[0];
    cJSON *out = cJSON_CreateObject();
    if (!cJSON_AddBoolToObject(out, "ready", ready) || (ready &&
        (!cJSON_AddStringToObject(out, "attempt", handoff.attempt) || !cJSON_AddStringToObject(out, "address", link.sta_ip)))) {
        cJSON_Delete(out); out = NULL;
    }
    return send_json(req, out);
}

static esp_err_t accept_wifi(httpd_req_t *req, cJSON *body)
{
    bool transfer = cJSON_IsTrue(item(body, "handoff"));
    const char *pw = string(body, "password");
    esp_err_t result = network_prepare_wifi(string(body, "ssid"), pw);
    if (pw) network_wipe(item(body, "password")->valuestring, strlen(pw));
    if (result == ESP_ERR_INVALID_ARG) return error(req, "400 Bad Request", "请检查网络名称和密码长度");
    if (result != ESP_OK) return error(req, "409 Conflict", "设备忙，请稍后重试");
    network_wipe(&handoff, sizeof(handoff));
    esp_netif_ip_info_t ap;
    if (transfer && (esp_netif_get_ip_info(access_point, &ap) != ESP_OK || !ap.ip.addr)) {
        network_finish_wifi_request(false);
        return error(req, "503 Service Unavailable", "热点地址暂不可用，请重试");
    }
    cJSON *reply = cJSON_CreateObject();
    bool ok = cJSON_AddStringToObject(reply, "result", "testing") != NULL;
    if (transfer) {
        network_random_string(handoff.attempt, sizeof(handoff.attempt) - 1);
        network_random_string(handoff.receipt, sizeof(handoff.receipt) - 1);
        network_random_string(handoff.ticket, sizeof(handoff.ticket) - 1);
        snprintf(handoff.origin, sizeof(handoff.origin), "http://" IPSTR, IP2STR(&ap.ip));
        handoff.expires_us = esp_timer_get_time() + 300000000LL;
        ok = ok && cJSON_AddStringToObject(reply, "lan_host", network_lan_host()) &&
             cJSON_AddStringToObject(reply, "attempt", handoff.attempt) && cJSON_AddStringToObject(reply, "receipt", handoff.receipt) &&
             cJSON_AddStringToObject(reply, "ticket", handoff.ticket);
    }
    if (!ok) { cJSON_Delete(reply); reply = NULL; }
    httpd_resp_set_status(req, "202 Accepted");
    esp_err_t err = send_json(req, reply);
    if (err != ESP_OK) network_wipe(&handoff, sizeof(handoff));
    if (transfer) network_finish_handoff_request(err == ESP_OK);
    else network_finish_wifi_request(err == ESP_OK);
    return err;
}

static esp_err_t confirm_handoff(httpd_req_t *req, cJSON *body, esp_netif_t *net, bool redeem)
{
    portal_network_t link;
    if (!handoff_saved(&link)) return error(req, "409 Conflict", "尚未完成本次连接，或交接已过期");
    const char *claim = string(body, redeem ? "ticket" : "receipt");
    if (redeem) {
        if (net != station || link.ap_ip[0] || !claim || !equal_secret(claim, handoff.ticket, sizeof(handoff.ticket) - 1))
            return error(req, "403 Forbidden", "请在同一局域网使用屏上配对码");
        network_wipe(&handoff, sizeof(handoff));
        return send_token(req);
    }
    if (net != access_point || !claim || !equal_secret(claim, handoff.receipt, sizeof(handoff.receipt) - 1))
        return error(req, "403 Forbidden", "连接回执无效");
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, "{}");
    if (err == ESP_OK) network_handoff_ack();
    return err;
}

static esp_err_t pair(httpd_req_t *req, cJSON *body)
{
    if (esp_timer_get_time() < next_pair) return error(req, "429 Too Many Requests", "尝试太频繁，请稍后再试");
    network_status_t status;
    dash_network_status(&status);
    const char *code = string(body, "code");
    bool match = code && equal_secret(code, status.pairing_code, sizeof(status.pairing_code) - 1);
    network_wipe(&status, sizeof(status));
    if (!match) {
        if (++pair_failures >= 5) { next_pair = esp_timer_get_time() + 30000000; pair_failures = 0; }
        return error(req, "403 Forbidden", "配对码有误，请查看设备屏幕");
    }
    pair_failures = 0;
    return send_token(req);
}

/* Accept-Encoding weights are ASCII decimals between zero and one. An explicit gzip entry
 * takes precedence over a wildcard, including when the client disables it with q=0. */
static bool accepts_gzip(char *header)
{
    bool wildcard = false;
    char *next = NULL;
    for (char *entry = strtok_r(header, ",", &next); entry; entry = strtok_r(NULL, ",", &next)) {
        entry += strspn(entry, " \t");
        size_t len = strcspn(entry, "; \t");
        bool gzip = len == 4 && !strncasecmp(entry, "gzip", len);
        if (!gzip && !(len == 1 && *entry == '*')) continue;
        char *param = strchr(entry, ';');
        bool enabled = true;
        if (param) {
            param += 1 + strspn(param + 1, " \t");
            if (strncasecmp(param, "q=", 2)) continue;
            param += 2;
            enabled = *param == '1' || (*param == '0' && param[1] == '.' &&
                      strcspn(param + 2, "123456789") < strspn(param + 2, "0123456789"));
        }
        if (gzip) return enabled;
        wildcard = enabled;
    }
    return wildcard;
}
static esp_err_t send_page(httpd_req_t *req)
{
    char encoding[64];
    httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
    if (httpd_req_get_hdr_value_str(req, "Accept-Encoding", encoding, sizeof(encoding)) == ESP_OK && accepts_gzip(encoding)) {
        httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
        return httpd_resp_send(req, (const char *)portal_gz, portal_gz_end - portal_gz);
    }
    static size_t raw_len; /* measured once per boot: the embedded page never changes */
    if (!raw_len) raw_len = strlen(portal_html);
    return httpd_resp_send(req, portal_html, raw_len);
}

static esp_err_t handle(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    esp_netif_t *net = local_interface(req);
    if (!net) return error(req, "403 Forbidden", "请在设备所在的局域网内打开屏幕上的 IP 地址");
    if (strchr(req->uri, '?')) return error(req, "400 Bad Request", "请使用不带查询参数的设备地址");
    if (!strcmp(req->uri, "/")) {
        const char *policy = net == access_point ?
            "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self' http://*/api/handoff-ready; base-uri 'none'; frame-ancestors 'none'; form-action 'none'" :
            "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'; base-uri 'none'; frame-ancestors 'none'; form-action 'none'";
        httpd_resp_set_hdr(req, "Content-Security-Policy", policy);
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        return send_page(req);
    }
    if (!strcmp(req->uri, "/api/handoff-ready")) return handoff_probe(req, net);
    if (!strcmp(req->uri, "/api/handoff-status")) return handoff_status(req, net);
    bool pairing = !strcmp(req->uri, "/api/pair"), redeem = !strcmp(req->uri, "/api/handoff");
    bool ack = !strcmp(req->uri, "/api/handoff-ack");
    if (!pairing && !redeem && !ack && !authorized(req)) return error(req, "401 Unauthorized", "请先输入屏幕上的配对码");
    bool portfolio_req = !strcmp(req->uri, "/api/portfolio"), summary_req = !strcmp(req->uri, "/api/portfolio/summary");
    if (req->method == HTTP_GET) {
        if (summary_req) return send_summary(req);
        if (!strcmp(req->uri, "/api/link")) return send_network(req, net == access_point);
        return send_snapshot(req, portfolio_req);
    }
    bool config = !strcmp(req->uri, "/api/config"), wifi = !strcmp(req->uri, "/api/wifi");
    if (wifi && net != access_point) return error(req, "403 Forbidden", "请先连接设备的配网热点");
    bool calendar = !strcmp(req->uri, "/api/calendar");
    size_t limit = config ? CONFIG_BODY_MAX : portfolio_req ? PORTFOLIO_BODY_MAX : calendar ? 6000 : 512;
    cJSON *body = request_json(req, limit, config || portfolio_req);
    if (!body) return ESP_FAIL;
    esp_err_t err;
    if (pairing) err = pair(req, body);
    else if (redeem || ack) err = confirm_handoff(req, body, net, redeem);
    else if (wifi) err = accept_wifi(req, body);
    else if (!strcmp(req->uri, "/api/search")) err = search(req, body);
    else if (config) err = save_config(req, body);
    else if (portfolio_req) err = save_portfolio(req, body);
    else if (calendar) {
        cJSON *year = item(body, "year");
        const char *dates = string(body, "dates");
        esp_err_t result = dates && integer(year, 2027, 2099) ? calendar_import(year->valueint, dates) : ESP_ERR_INVALID_ARG;
        httpd_resp_set_type(req, "application/json");
        if (result == ESP_OK) err = httpd_resp_sendstr(req, "{}");
        else if (result == ESP_ERR_INVALID_ARG) err = error(req, "400 Bad Request", "请检查年份和完整休市日期列表");
        else err = error(req, "503 Service Unavailable", "日历未能保存，请重试");
    }
    else if (!strcmp(req->uri, "/api/preview")) err = preview(req, body);
    else {
        esp_err_t result = ESP_OK;
        if (!strcmp(req->uri, "/api/setup")) dash_network_setup();
        else result = network_request_scan();
        httpd_resp_set_type(req, "application/json");
        if (result == ESP_OK) err = httpd_resp_sendstr(req, "{}");
        else err = error(req, "409 Conflict", "设备正在连接或搜索，请稍后重试");
    }
    cJSON_Delete(body);
    if (portfolio_req && err == ESP_OK) return send_snapshot(req, true);
    return err;
}

esp_err_t network_portal_start(esp_netif_t *sta, esp_netif_t *ap)
{
    station = sta; access_point = ap;
    network_wipe(&handoff, sizeof(handoff));
    network_random_string(bearer, sizeof(bearer) - 1);
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 10240;
    config.max_req_hdr_len = 1536;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 3;
    config.send_wait_timeout = 3;
    static const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = handle},
        {.uri = "/api/pair", .method = HTTP_POST, .handler = handle},
        {.uri = "/api/config", .method = HTTP_GET, .handler = handle},
        {.uri = "/api/config", .method = HTTP_POST, .handler = handle},
        {.uri = "/api/portfolio", .method = HTTP_GET, .handler = handle},
        {.uri = "/api/portfolio", .method = HTTP_POST, .handler = handle},
        {.uri = "/api/portfolio/summary", .method = HTTP_GET, .handler = handle},
        {.uri = "/api/link", .method = HTTP_GET, .handler = handle},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = handle},
        {.uri = "/api/setup", .method = HTTP_POST, .handler = handle},
        {.uri = "/api/scan", .method = HTTP_POST, .handler = handle},
        {.uri = "/api/preview", .method = HTTP_POST, .handler = handle},
        {.uri = "/api/calendar", .method = HTTP_POST, .handler = handle},
        {.uri = "/api/search", .method = HTTP_POST, .handler = handle},
        {.uri = "/api/handoff-ready", .method = HTTP_GET, .handler = handle},
        {.uri = "/api/handoff-ready", .method = HTTP_OPTIONS, .handler = handle},
        {.uri = "/api/handoff-status", .method = HTTP_GET, .handler = handle},
        {.uri = "/api/handoff-ack", .method = HTTP_POST, .handler = handle},
        {.uri = "/api/handoff", .method = HTTP_POST, .handler = handle},
    };
    config.max_uri_handlers = sizeof(routes) / sizeof(routes[0]);
    httpd_handle_t server;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) return err;
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) { httpd_stop(server); return err; }
    }
    return ESP_OK;
}
