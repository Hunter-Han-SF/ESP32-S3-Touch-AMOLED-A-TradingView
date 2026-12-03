#include "market_parse.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "calendar.h"

#define CHINA_OFFSET (8 * 3600)
#define CLOCK_FLOOR 1704067200LL /* 2024-01-01 UTC; an unset ESP clock starts in 1970 */

static int digits(const char *s, size_t n)
{
    int value = 0;
    for (size_t i = 0; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9') return -1;
        value = value * 10 + (s[i] - '0');
    }
    return value;
}

bool market_symbol_valid(const char *symbol)
{
    return symbol && (strncmp(symbol, "sh", 2) == 0 || strncmp(symbol, "sz", 2) == 0) &&
           digits(symbol + 2, 6) >= 0 && symbol[8] == '\0';
}

static bool leap(int year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

/* Chinese civil date to UTC midnight in China, independent of process timezone. */
static time_t date_start(const char *s, bool dashed)
{
    static const int month_days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (dashed && (s[4] != '-' || s[7] != '-')) return 0;
    int year = digits(s, 4), month = digits(s + (dashed ? 5 : 4), 2);
    int day = digits(s + (dashed ? 8 : 6), 2);
    if (year < 1990 || year > 2099 || month < 1 || month > 12 || day < 1 ||
        day > month_days[month - 1] + (month == 2 && leap(year))) return 0;
    int years = year - 1970;
    int days = years * 365 + (year - 1) / 4 - 1969 / 4 + day - 1;
    for (int i = 1; i < month; ++i) days += month_days[i - 1] + (i == 2 && leap(year));
    return (time_t)days * 86400 - CHINA_OFFSET;
}

time_t market_minute_day(time_t utc)
{
    if (utc < CLOCK_FLOOR) return 0;
    /* Before the first regular minute, the latest history still belongs to the previous session. */
    time_t local_midnight = (utc + CHINA_OFFSET - (9 * 60 + 30) * 60) / 86400 * 86400;
    for (int back = 0; back < 32; ++back, local_midnight -= 86400) {
        struct tm t;
        if (!gmtime_r(&local_midnight, &t)) return 0;
        int trading = calendar_day(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
        if (trading != 0) return trading > 0 ? local_midnight - CHINA_OFFSET : 0;
    }
    return 0;
}

bool market_chart_spark(const chart_t *chart, time_t day, dash_watch_spark_t *out)
{
    if (!out) return false;
    out->count = 0;
    if (!chart || chart->period != PERIOD_MINUTE || chart->count < 2 || chart->count > DASH_POINTS_MAX ||
        !day || date_start(chart->date, true) != day) return false;
    size_t n = chart->count < DASH_SPARK_POINTS ? chart->count : DASH_SPARK_POINTS;
    for (size_t i = 0; i < n; ++i) {
        const chart_point_t *row = &chart->points[i * (chart->count - 1) / (n - 1)];
        time_t stamp = day + digits(row->stamp, 2) * 3600 + digits(row->stamp + 2, 2) * 60;
        out->points[i] = (dash_spark_point_t){stamp, row->close};
    }
    out->count = (uint8_t)n;
    return true;
}

static bool has_after_hours(const security_t *s, int ymd)
{
    if (!s) return false;
    if (ymd >= 20260706) return s->kind == ASSET_STOCK || s->kind == ASSET_ETF;
    return s->kind == ASSET_STOCK && (!strncmp(s->symbol, "sh688", 5) ||
           !strncmp(s->symbol, "sh689", 5) || !strncmp(s->symbol, "sz30", 4));
}

market_session_t market_session(time_t utc, const security_t *detail)
{
    if (utc < CLOCK_FLOOR) return MARKET_NO_TIME;
    struct tm t;
    time_t cn = utc + CHINA_OFFSET;
    if (!gmtime_r(&cn, &t)) return MARKET_NO_TIME;
    int year = t.tm_year + 1900, month = t.tm_mon + 1;
    int cal = calendar_day(year, month, t.tm_mday);
    if (cal < 0) return MARKET_UNKNOWN_YEAR;
    if (!cal) return MARKET_HOLIDAY;
    int hm = t.tm_hour * 100 + t.tm_min;
    if (hm < 915) return MARKET_PREOPEN;
    if (hm < 925) return MARKET_OPEN_AUCTION;
    if (hm < 930) return MARKET_WAIT_OPEN;
    if (hm < 1130) return MARKET_MORNING;
    if (hm < 1300) return MARKET_LUNCH;
    if (hm < 1457) return MARKET_AFTERNOON;
    if (hm < 1500) return MARKET_CLOSE_AUCTION;
    bool after = has_after_hours(detail, year * 10000 + month * 100 + t.tm_mday);
    if (hm < 1505) return after ? MARKET_WAIT_AFTER : MARKET_REGULAR_CLOSE;
    if (hm < 1530) return after ? MARKET_AFTER_HOURS : MARKET_REGULAR_CLOSE;
    return MARKET_CLOSED;
}

const char *market_session_name(market_session_t session)
{
    static const char *const names[] = {
        [MARKET_NO_TIME] = "待校时", [MARKET_UNKNOWN_YEAR] = "日历待更新",
        [MARKET_HOLIDAY] = "休市", [MARKET_PREOPEN] = "开市前",
        [MARKET_OPEN_AUCTION] = "开盘集合竞价", [MARKET_WAIT_OPEN] = "等待连续竞价",
        [MARKET_MORNING] = "连续竞价", [MARKET_LUNCH] = "午间休市",
        [MARKET_AFTERNOON] = "连续竞价", [MARKET_CLOSE_AUCTION] = "收盘集合竞价",
        [MARKET_REGULAR_CLOSE] = "竞价收盘", [MARKET_WAIT_AFTER] = "等待盘后交易",
        [MARKET_AFTER_HOURS] = "盘后固定价格交易", [MARKET_CLOSED] = "已收盘",
    };
    return names[session];
}

static double decimal(const char *s)
{
    if (!s || *s < '0' || *s > '9') return NAN;
    const char *p = s;
    while (*p >= '0' && *p <= '9') ++p;
    if (*p == '.') {
        ++p;
        if (*p < '0' || *p > '9') return NAN;
        while (*p >= '0' && *p <= '9') ++p;
    }
    if (*p || p - s > 24) return NAN;
    double result = strtod(s, NULL);
    return result < 1e17 ? result : NAN;
}

static double price(const char *s)
{
    double value = decimal(s);
    return value > 0 ? value : NAN;
}

static time_t source_time(const char *date, const char *clock, bool sina)
{
    if (strlen(date) != (sina ? 10 : 14)) return 0;
    if (sina && (strlen(clock) != 8 || clock[2] != ':' || clock[5] != ':')) return 0;
    time_t day = date_start(date, sina);
    const char *s = sina ? clock : date + 8;
    int h = digits(s, 2), m = digits(s + (sina ? 3 : 2), 2), sec = digits(s + (sina ? 6 : 4), 2);
    if (!day || h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59) return 0;
    return day + h * 3600 + m * 60 + sec;
}

static bool known_quantity(const security_t *s)
{
    return s->kind == ASSET_STOCK || s->kind == ASSET_ETF;
}

static void book_level(const char *p, const char *sz, double scale, double *out_p, double *out_sz)
{
    double value = price(p), size = decimal(sz) * scale;
    *out_p = *out_sz = NAN;
    if (isfinite(value) && size > 0) {
        *out_p = value;
        *out_sz = size;
    }
}

bool market_quote_parse(char *line, bool sina, const security_t *security, time_t fetched, quote_t *out)
{
    if (!line || !security || !out || !market_symbol_valid(security->symbol)) return false;
    const char *prefix = sina ? "var hq_str_" : "v_";
    size_t prefix_len = strlen(prefix);
    if (strncmp(line, prefix, prefix_len) || strncmp(line + prefix_len, security->symbol, 8) ||
        strncmp(line + prefix_len + 8, "=\"", 2)) return false;
    char *p = line + prefix_len + 10;
    char *end = strchr(p, '"');
    if (!end || end[1] != ';' || end[2] != '\0') return false;
    *end = '\0';
    /* Only the first 38 fields are relevant. Empty fields retain their positions. */
    char *f[38] = {0};
    size_t n = 0;
    char delim = sina ? ',' : '~';
    while (n < sizeof(f)/sizeof(f[0])) {
        f[n++] = p;
        p = strchr(p, delim);
        if (!p) break;
        *p++ = '\0';
    }
    if (n < (sina ? 32 : 31) || (!sina && strcmp(f[2], security->symbol + 2))) return false;
    quote_t q = {0};
    q.price = price(f[3]);
    q.asof = source_time(f[30], f[31], sina);
    if (!isfinite(q.price) || !q.asof || fetched < CLOCK_FLOOR || q.asof > fetched + 120) return false;
    q.fetched = fetched;
    strcpy(q.symbol, security->symbol);
    strcpy(q.source, sina ? "新浪" : "腾讯");
    q.previous = price(f[sina ? 2 : 4]);
    q.open = price(f[sina ? 1 : 5]);
    q.high = price(f[sina ? 4 : 33]);
    q.low = price(f[sina ? 5 : 34]);
    if (q.low > q.high) q.low = q.high = NAN;
    double raw_volume = decimal(f[sina ? 8 : 6]);
    /* Some inactive/pre-open assignments merely re-stamp the previous close. */
    if (raw_volume == 0 && !isfinite(q.open) && !isfinite(q.high) && !isfinite(q.low) &&
        q.price == q.previous) return false;
    double qty_scale = known_quantity(security) ? (sina ? 1 : 100) : NAN;
    q.volume = raw_volume * qty_scale;
    q.amount = decimal(f[sina ? 9 : 37]) * (sina ? 1 : 10000);
    /* Bond unit conventions vary. Only publish verified prices and timestamps. */
    if (security->kind == ASSET_BOND) q.amount = NAN;
    for (int i = 0; i < 5; ++i) {
        int b = (sina ? 10 : 9) + 2 * i, a = b + 10;
        book_level(f[b + sina], f[b + !sina], qty_scale, &q.bid[i], &q.bid_size[i]);
        book_level(f[a + sina], f[a + !sina], qty_scale, &q.ask[i], &q.ask_size[i]);
    }
    *out = q;
    return true;
}

/* cJSON uses strtod, which also accepts leading zeroes and incomplete fractions. */
static const char *json_number_end(const char *p, const char *end)
{
    if (*p == '-') ++p;
    if (p == end || !isdigit((unsigned char)*p)) return NULL;
    if (*p == '0') ++p;
    else while (p < end && isdigit((unsigned char)*p)) ++p;
    if (p < end && *p == '.') {
        if (++p == end || !isdigit((unsigned char)*p)) return NULL;
        while (p < end && isdigit((unsigned char)*p)) ++p;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        ++p;
        if (p < end && (*p == '+' || *p == '-')) ++p;
        if (p == end || !isdigit((unsigned char)*p)) return NULL;
        while (p < end && isdigit((unsigned char)*p)) ++p;
    }
    return p == end || strchr(" \r\n\t,]}", *p) ? p : NULL;
}

/* Bound cJSON stack depth and DOM allocations. Encoded NULs would alias C keys/values. */
static bool bounded_json(const char *body, size_t length, unsigned token_limit)
{
    if (!length || length > MARKET_BODY_LIMIT || memchr(body, 0, length)) return false;
    int depth = 0;
    unsigned tokens = 0;
    bool string = false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = body[i];
        if (string) {
            if (c == '\\') {
                if (++i == length) return false;
                if (body[i] == 'u') {
                    if (length - i < 5 || !memcmp(body + i + 1, "0000", 4)) return false;
                    for (int j = 0; j < 4; ++j) if (!isxdigit((unsigned char)body[++i])) return false;
                }
            } else if (c == '"') string = false;
            else if (c < 0x20) return false;
        } else if (c == '"') string = true;
        else if (c == '[' || c == '{') {
            if (++depth > 16) return false;
            ++tokens;
        } else if (c == ']' || c == '}') {
            if (--depth < 0) return false;
        } else if (c == ',') ++tokens;
        else if (c == '-' || isdigit(c)) {
            const char *end = json_number_end(body + i, body + length);
            if (!end) return false;
            i = (size_t)(end - body) - 1;
        } else if (c < 0x20 && c != '\t' && c != '\r' && c != '\n') return false;
        if (tokens > token_limit) return false;
    }
    return depth == 0 && !string;
}

/* A sorted bounded window. Provider corrections replace the previous point for that stamp. */
static void insert_point(chart_t *chart, const chart_point_t *p)
{
    size_t lo = 0, hi = chart->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (strcmp(chart->points[mid].stamp, p->stamp) < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo < chart->count && !strcmp(chart->points[lo].stamp, p->stamp)) {
        chart->points[lo] = *p;
        return;
    }
    if (chart->count == DASH_POINTS_MAX) {
        if (!lo) return;
        memmove(chart->points, chart->points + 1, (lo - 1) * sizeof(*p));
        --lo;
    } else {
        memmove(chart->points + lo + 1, chart->points + lo, (chart->count - lo) * sizeof(*p));
        ++chart->count;
    }
    chart->points[lo] = *p;
}

static void parse_minutes(const cJSON *container, const security_t *s, chart_t *chart)
{
    const char *date = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(container, "date"));
    if (!date || strlen(date) != 8) return;
    time_t day = date_start(date, false);
    if (!day || day > chart->fetched + 120) return;
    snprintf(chart->date, sizeof(chart->date), "%.4s-%.2s-%.2s", date, date + 4, date + 6);
    bool after = has_after_hours(s, digits(date, 8));
    cJSON *rows = cJSON_GetObjectItemCaseSensitive(container, "data");
    if (!cJSON_IsArray(rows)) return;
    cJSON *row;
    cJSON_ArrayForEach(row, rows) {
        char *text = cJSON_GetStringValue(row);
        if (!text || strlen(text) < 6 || text[4] != ' ') continue;
        int h = digits(text, 2), m = digits(text + 2, 2);
        int hm = h * 100 + m;
        if (m < 0 || m >= 60 || day + h * 3600 + m * 60 > chart->fetched + 120) continue;
        if (!(hm >= 930 && hm <= 1130) && !(hm >= 1300 && hm <= 1500) &&
            !(after && hm >= 1505 && hm <= 1530)) continue;
        char *px = text + 5;
        while (*px == ' ') ++px;
        char *vol = strchr(px, ' '), *amount = NULL;
        if (vol) {
            *vol++ = 0;
            while (*vol == ' ') ++vol;
            amount = strchr(vol, ' ');
            if (amount) {
                *amount++ = 0;
                while (*amount == ' ') ++amount;
                char *end = strchr(amount, ' ');
                if (end) *end = 0;
            }
        }
        chart_point_t p = {.open = NAN, .high = NAN, .low = NAN, .close = price(px),
                           .volume = known_quantity(s) ? decimal(vol) * 100 : NAN,
                           .amount = known_quantity(s) ? decimal(amount) : NAN};
        if (!isfinite(p.close)) continue;
        memcpy(p.stamp, text, 4);
        insert_point(chart, &p);
    }
}

static double json_decimal(const cJSON *field)
{
    if (cJSON_IsNumber(field)) {
        double value = field->valuedouble;
        return value >= 0 && value < 1e17 ? value : NAN;
    }
    return decimal(cJSON_GetStringValue(field));
}

static void parse_bars(const cJSON *rows, const security_t *s, chart_t *chart)
{
    if (!cJSON_IsArray(rows)) return;
    cJSON *row;
    cJSON_ArrayForEach(row, rows) {
        if (!cJSON_IsArray(row)) continue;
        const char *date = cJSON_GetStringValue(cJSON_GetArrayItem(row, 0));
        if (!date || strlen(date) != 10) continue;
        time_t day = date_start(date, true);
        if (!day || day > chart->fetched + 120) continue;
        chart_point_t p = {.open = json_decimal(cJSON_GetArrayItem(row, 1)),
                           .close = json_decimal(cJSON_GetArrayItem(row, 2)),
                           .high = json_decimal(cJSON_GetArrayItem(row, 3)),
                           .low = json_decimal(cJSON_GetArrayItem(row, 4)),
                           .volume = known_quantity(s) ? json_decimal(cJSON_GetArrayItem(row, 5)) * 100 : NAN,
                           .amount = NAN};
        if (!(p.low > 0 && p.open >= p.low && p.close >= p.low &&
              p.open <= p.high && p.close <= p.high)) continue;
        strcpy(p.stamp, date);
        insert_point(chart, &p);
    }
    if (chart->count) strcpy(chart->date, chart->points[chart->count - 1].stamp);
}

bool market_chart_parse(const char *body, size_t length, const security_t *security,
                        chart_period_t period, time_t fetched, chart_t *out)
{
    if (!body || !security || !out || !market_symbol_valid(security->symbol) ||
        (unsigned)period > PERIOD_MONTH || fetched < CLOCK_FLOOR || !bounded_json(body, length, 4096)) return false;
    cJSON *root = cJSON_ParseWithLengthOpts(body, length + 1, NULL, true);
    if (!root) return false;
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
    cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    cJSON *entry = cJSON_GetObjectItemCaseSensitive(data, security->symbol);
    out->count = 0;
    out->date[0] = '\0';
    out->adjusted = false;
    out->fetched = fetched;
    out->period = period;
    strcpy(out->symbol, security->symbol);
    if (cJSON_IsNumber(code) && code->valuedouble == 0 && cJSON_IsObject(entry)) {
        if (period == PERIOD_MINUTE) {
            parse_minutes(cJSON_GetObjectItemCaseSensitive(entry, "data"), security, out);
        } else {
            static const char *const keys[] = {NULL, "qfqday", "qfqweek", "qfqmonth"};
            if (known_quantity(security)) {
                parse_bars(cJSON_GetObjectItemCaseSensitive(entry, keys[period]), security, out);
                out->adjusted = out->count != 0;
            }
            if (!out->count) parse_bars(cJSON_GetObjectItemCaseSensitive(entry, keys[period] + 3), security, out);
        }
    }
    cJSON_Delete(root);
    return out->count != 0;
}

static bool sector_name_valid(const char *name)
{
    if (!name || strnlen(name, DASH_NAME_LEN) == DASH_NAME_LEN) return false;
    const unsigned char *p = (const unsigned char *)name;
    bool visible = false;
    while (*p) {
        uint32_t cp = *p++, minimum = 0;
        unsigned extra = 0;
        if (cp >= 0xf0 && cp <= 0xf4) { cp &= 7; minimum = 0x10000; extra = 3; }
        else if (cp >= 0xe0 && cp <= 0xef) { cp &= 15; minimum = 0x800; extra = 2; }
        else if (cp >= 0xc2 && cp <= 0xdf) { cp &= 31; minimum = 0x80; extra = 1; }
        else if (cp >= 0x80) return false;
        while (extra--) {
            if ((*p & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (*p++ & 63);
        }
        if (cp < minimum || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) || cp < 0x20 ||
            (cp >= 0x7f && cp <= 0x9f) || (cp >= 0x200b && cp <= 0x200f) ||
            (cp >= 0x2028 && cp <= 0x202e) || (cp >= 0x2060 && cp <= 0x206f) || cp == 0xfeff) return false;
        if (cp != ' ' && cp != 0xa0 && cp != 0x3000 && !(cp >= 0x2000 && cp <= 0x200a)) visible = true;
    }
    return visible;
}

/* Borrow names from the bounded DOM until duplicates have been resolved and sorted. */
typedef struct {
    const char *code, *name;
    double change_pct, turnover;
    time_t asof;
} sector_candidate_t;

static bool sector_candidate(const cJSON *row, time_t fetched, sector_candidate_t *candidate)
{
    if (!cJSON_IsObject(row)) return false;
    const char *code = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(row, "f12"));
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(row, "f14"));
    double change = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(row, "f3"));
    double amount = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(row, "f6"));
    double stamp = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(row, "f124"));
    if (!code || strlen(code) != 6 || strncmp(code, "BK", 2) || digits(code + 2, 4) < 0 ||
        !sector_name_valid(name) || !isfinite(change) || !isfinite(amount) || amount < 0 ||
        !isfinite(stamp) || stamp < CLOCK_FLOOR || stamp >= 4102444800.0 ||
        stamp > (double)fetched + 120 || stamp != floor(stamp)) return false;
    *candidate = (sector_candidate_t){code, name, change, amount, (time_t)stamp};
    return true;
}

static int sector_rank(const void *left, const void *right)
{
    const sector_candidate_t *a = left, *b = right;
    if (a->turnover != b->turnover) return a->turnover > b->turnover ? -1 : 1;
    return strcmp(a->code, b->code);
}

static void sector_rows(const cJSON *rows, time_t fetched, sector_snapshot_t *out)
{
    sector_candidate_t candidates[MARKET_SECTOR_ROW_LIMIT];
    size_t count = 0;
    const cJSON *row;
    cJSON_ArrayForEach(row, rows) {
        sector_candidate_t next;
        if (!sector_candidate(row, fetched, &next)) continue;
        size_t i = 0;
        while (i < count && strcmp(candidates[i].code, next.code)) ++i;
        if (i == count) ++count;
        else if (next.asof < candidates[i].asof ||
                 (next.asof == candidates[i].asof && next.turnover <= candidates[i].turnover)) continue;
        candidates[i] = next;
    }
    if (!count) return;
    /* Turnover resets each trading day. Rank only the latest source day in China. */
    time_t newest = candidates[0].asof;
    for (size_t i = 1; i < count; ++i) if (candidates[i].asof > newest) newest = candidates[i].asof;
    time_t midnight = (newest + CHINA_OFFSET) / 86400 * 86400 - CHINA_OFFSET;
    size_t same_day = 0;
    for (size_t i = 0; i < count; ++i) {
        if (candidates[i].asof >= midnight) candidates[same_day++] = candidates[i];
    }
    qsort(candidates, same_day, sizeof(candidates[0]), sector_rank);
    out->count = same_day < DASH_SECTOR_MAX ? same_day : DASH_SECTOR_MAX;
    out->fetched = fetched;
    for (size_t i = 0; i < out->count; ++i) {
        const sector_candidate_t *c = &candidates[i];
        sector_row_t *r = &out->rows[i];
        strcpy(r->code, c->code);
        strcpy(r->name, c->name);
        r->change_pct = c->change_pct;
        r->turnover = c->turnover;
        r->asof = c->asof;
        if (r->asof > out->asof) out->asof = r->asof;
    }
}

bool market_sector_parse(const char *body, size_t length, time_t fetched, sector_snapshot_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!body || length > MARKET_SECTOR_BODY_LIMIT || fetched < CLOCK_FLOOR ||
        !bounded_json(body, length, 512)) return false;
    const char *end;
    cJSON *root = cJSON_ParseWithLengthOpts(body, length, &end, false);
    if (!root) return false;
    while (end < body + length && strchr(" \r\n\t", *end)) ++end;
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *rows = cJSON_GetObjectItemCaseSensitive(data, "diff");
    double rc = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(root, "rc"));
    double total = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(data, "total"));
    int n = cJSON_GetArraySize(rows);
    if (end == body + length && rc == 0 && cJSON_IsObject(data) && cJSON_IsArray(rows) &&
        n > 0 && n <= MARKET_SECTOR_ROW_LIMIT && isfinite(total) && total >= n && total == floor(total)) {
        sector_rows(rows, fetched, out);
    }
    cJSON_Delete(root);
    return out->count != 0;
}
