#include "market_parse.h"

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

/* Bound both recursive cJSON stack depth and the number of small DOM allocations. */
static bool bounded_json(const char *body, size_t length)
{
    if (!length || length > MARKET_BODY_LIMIT || memchr(body, 0, length)) return false;
    int depth = 0, tokens = 0;
    bool string = false;
    for (size_t i = 0; i < length; ++i) {
        char c = body[i];
        if (string) {
            if (c == '\\') ++i;
            else if (c == '"') string = false;
            else if ((unsigned char)c < 0x20) return false;
        } else if (c == '"') string = true;
        else if (c == '[' || c == '{') {
            if (++depth > 16) return false;
            ++tokens;
        } else if (c == ']' || c == '}') {
            if (--depth < 0) return false;
        } else if (c == ',') ++tokens;
        if (tokens > 4096) return false;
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
        (unsigned)period > PERIOD_MONTH || fetched < CLOCK_FLOOR || !bounded_json(body, length)) return false;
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
