#include "lookup_parse.h"

#include <limits.h>
#include <string.h>
#include "cJSON.h"

static bool digit(char c) { return c >= '0' && c <= '9'; }
static bool letter(char c) { return c >= 'a' && c <= 'z'; }
static unsigned char lower(unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }

/* Return the visible substring of a bounded UTF-8 label. Reject overlong encodings,
 * surrogate halves, controls and invisible directional formatting. */
static bool text_span(const char *text, size_t length, size_t *first, size_t *end)
{
    const unsigned char *s = (const unsigned char *)text;
    *first = length;
    *end = 0;
    for (size_t i = 0; i < length;) {
        size_t start = i;
        uint32_t cp = s[i++], floor = 0;
        unsigned extra = 0;
        if (cp >= 0xf0 && cp <= 0xf4) { cp &= 7; floor = 0x10000; extra = 3; }
        else if (cp >= 0xe0 && cp <= 0xef) { cp &= 15; floor = 0x800; extra = 2; }
        else if (cp >= 0xc2 && cp <= 0xdf) { cp &= 31; floor = 0x80; extra = 1; }
        else if (cp >= 0x80) return false;
        if (extra > length - i) return false;
        while (extra--) {
            if ((s[i] & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (s[i++] & 63);
        }
        if (cp < floor || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) || cp < 32 ||
            (cp >= 0x7f && cp <= 0x9f) || (cp >= 0x200b && cp <= 0x200f) ||
            (cp >= 0x2028 && cp <= 0x202e) || (cp >= 0x2060 && cp <= 0x206f) || cp == 0xfeff) return false;
        if (cp != ' ' && cp != 0xa0 && cp != 0x3000 && !(cp >= 0x2000 && cp <= 0x200a)) {
            if (*first == length) *first = start;
            *end = i;
        }
    }
    return *end != 0;
}

static bool digits_only(const char *s)
{
    if (!*s) return false;
    while (*s) if (!digit(*s++)) return false;
    return true;
}

static bool market_prefix(const char *s)
{
    return !strncmp(s, "sh", 2) || !strncmp(s, "sz", 2);
}

bool lookup_prepare_query(const char *text, lookup_query_t *query)
{
    if (!text || !query) return false;
    size_t n = strnlen(text, DASH_SEARCH_QUERY_BYTES + 1), first, end;
    if (n > DASH_SEARCH_QUERY_BYTES || !text_span(text, n, &first, &end)) return false;
    *query = (lookup_query_t){0};
    char *s = query->text;
    n = end - first;
    for (size_t i = 0; i < n; ++i) s[i] = (char)lower((unsigned char)text[first + i]);

    /* sh000001, SH.000001 and 000001.SZ all use the same upstream numeric query. */
    if (market_prefix(s)) {
        char *code = s + 2 + (s[2] == '.');
        if (digits_only(code)) {
            if (strlen(code) > 6) return false;
            memcpy(query->market, s, 2);
            memmove(s, code, strlen(code) + 1);
        }
    } else if (n >= 4 && s[n - 3] == '.' && market_prefix(s + n - 2)) {
        s[n - 3] = '\0';
        if (!digits_only(s) || n - 3 > 6) return false;
        memcpy(query->market, s + n - 2, 2);
    }
    query->numeric = digits_only(s);
    query->pinyin = letter(s[0]);
    for (const char *p = s; *p && query->pinyin; ++p)
        if (!letter(*p) && !digit(*p)) query->pinyin = false;
    return true;
}

void lookup_build_url(lookup_source_t source, const lookup_query_t *query, char url[LOOKUP_URL_BYTES])
{
    static const char east[] = "https://searchapi.eastmoney.com/api/suggest/get?type=14&count=16&input=";
    static const char tencent[] = "https://smartbox.gtimg.cn/s3/?v=2&t=all&q=";
    static const char hex[] = "0123456789ABCDEF";
    _Static_assert(sizeof(east) + 3 * DASH_SEARCH_QUERY_BYTES <= LOOKUP_URL_BYTES, "Eastmoney URL capacity");
    _Static_assert(sizeof(tencent) + 3 * DASH_SEARCH_QUERY_BYTES <= LOOKUP_URL_BYTES, "Tencent URL capacity");
    strcpy(url, source == LOOKUP_EASTMONEY ? east : tencent);
    char *out = url + strlen(url);
    for (const unsigned char *p = (const unsigned char *)query->text; *p; ++p) {
        unsigned char c = *p;
        if (letter((char)c) || digit((char)c) || c == '-' || c == '.' || c == '_' || c == '~') *out++ = (char)c;
        else { *out++ = '%'; *out++ = hex[c >> 4]; *out++ = hex[c & 15]; }
    }
    *out = '\0';
}

static bool contains_folded(const char *s, const char *needle)
{
    for (; *s; ++s) {
        const unsigned char *a = (const unsigned char *)s, *b = (const unsigned char *)needle;
        while (*b && lower(*a) == *b) { ++a; ++b; }
        if (!*b) return true;
    }
    return false;
}

static void add_candidate(const lookup_query_t *query, dash_search_result_t *out, const char *market,
                          const char *code, const char *name, asset_kind_t kind)
{
    if (out->count == DASH_SEARCH_MAX || (query->market[0] && strcmp(market, query->market)) ||
        (query->numeric && strncmp(code, query->text, strlen(query->text)))) return;
    if (strlen(code) != 6 || !digits_only(code)) return;
    char symbol[9];
    memcpy(symbol, market, 2);
    memcpy(symbol + 2, code, 7);
    for (size_t i = 0; i < out->count; ++i) if (!strcmp(out->items[i].symbol, symbol)) return;
    size_t n = strnlen(name, DASH_NAME_LEN), first, end;
    if (n == DASH_NAME_LEN || !text_span(name, n, &first, &end)) return;
    security_t *s = &out->items[out->count++];
    *s = (security_t){.kind = kind};
    memcpy(s->symbol, symbol, sizeof(symbol));
    memcpy(s->name, name + first, end - first);
}

static bool a_share(bool sh, const char *code)
{
    return sh ? !strncmp(code, "60", 2) || !strncmp(code, "688", 3) || !strncmp(code, "689", 3) :
                !strncmp(code, "00", 2) || !strncmp(code, "30", 2);
}

static bool etf_code(bool sh, const char *code)
{
    return sh ? code[0] == '5' && code[1] != '0' : !strncmp(code, "159", 3);
}

static bool convertible(bool sh, const char *code)
{
    return sh ? !strncmp(code, "110", 3) || !strncmp(code, "111", 3) || !strncmp(code, "113", 3) || !strncmp(code, "118", 3) :
                !strncmp(code, "123", 3) || !strncmp(code, "127", 3) || !strncmp(code, "128", 3);
}

/* These feeds need at most four container levels. Bound cJSON stack and DOM nodes
 * before allocating. An escaped NUL would silently shorten a decoded C string. */
static bool bounded_json(const char *s, size_t length)
{
    unsigned depth = 0, tokens = 0;
    bool string = false;
    for (size_t i = 0; i < length; ++i) {
        char c = s[i];
        if (!c) return false;
        if (string && c == '\\') {
            if (++i == length || (unsigned char)s[i] < 32 ||
                (length - i >= 5 && !memcmp(s + i, "u0000", 5))) return false;
        } else if (c == '"') string = !string;
        else if ((unsigned char)c < 32 && (string || (c != '\t' && c != '\n' && c != '\r'))) return false;
        else if (!string && (c == '[' || c == '{')) { if (++depth > 6) return false; ++tokens; }
        else if (!string && (c == ']' || c == '}')) { if (!depth) return false; --depth; }
        else if (!string && c == ',') ++tokens;
        if (tokens > 384) return false;
    }
    return !string && !depth;
}

static cJSON *field(const cJSON *row, const char *key) { return cJSON_GetObjectItemCaseSensitive(row, key); }
static const char *string_field(const cJSON *row, const char *key) { return cJSON_GetStringValue(field(row, key)); }

static bool eastmoney_rows(const cJSON *root, const lookup_query_t *query, dash_search_result_t *out)
{
    const cJSON *table = field(root, "QuotationCodeTable"), *status = field(table, "Status");
    const cJSON *total = field(table, "TotalCount"), *rows = field(table, "Data");
    if (!cJSON_IsNumber(status) || status->valuedouble != 0 || !cJSON_IsNumber(total) ||
        total->valuedouble < 0 || total->valuedouble > INT_MAX || total->valuedouble != total->valueint) return false;
    if (cJSON_IsNull(rows)) return total->valueint == 0;
    if (!cJSON_IsArray(rows)) return false;
    int seen = 0;
    const cJSON *row;
    cJSON_ArrayForEach(row, rows) {
        const char *category = string_field(row, "Classify"), *code = string_field(row, "Code");
        const char *name = string_field(row, "Name");
        const cJSON *mkt = field(row, "MktNum"), *id = field(row, "QuoteID"), *security_type = field(row, "SecurityType");
        if (++seen > 16 || !category || !code || !name || !mkt || !id || !security_type) return false;
        const char *market = cJSON_GetStringValue(mkt);
        if (!market || (strcmp(market, "1") && strcmp(market, "0")) || strlen(code) != 6 || !digits_only(code)) continue;
        const char *qid = cJSON_GetStringValue(id), *type = cJSON_GetStringValue(security_type);
        if (!qid || !type || qid[0] != market[0] || qid[1] != '.' || strcmp(qid + 2, code)) continue;
        bool sh = market[0] == '1';
        asset_kind_t kind;
        if (((!strcmp(category, "AStock") && !strcmp(type, sh ? "1" : "2")) ||
             (sh && !strcmp(category, "23") && !strcmp(type, "25"))) && a_share(sh, code)) kind = ASSET_STOCK;
        else if (!strcmp(category, "Index") && !strcmp(type, "5")) kind = ASSET_INDEX;
        else if (!strcmp(category, "Fund") && !strcmp(type, "8") && etf_code(sh, code) &&
                 contains_folded(name, "etf") && !strstr(name, "联接") && !contains_folded(name, "lof")) kind = ASSET_ETF;
        else if (!strcmp(category, "Bond") && !strcmp(type, sh ? "21" : "16") &&
                 convertible(sh, code) && strstr(name, "转债")) kind = ASSET_BOND;
        else continue;
        add_candidate(query, out, sh ? "sh" : "sz", code, name, kind);
    }
    return seen <= total->valueint && (seen || !total->valueint);
}

static bool tencent_rows(char *rows, const lookup_query_t *query, dash_search_result_t *out)
{
    if (!rows) return false;
    if (!strcmp(rows, "N") || !*rows) return true;
    unsigned count = 0;
    for (char *row = rows, *next; row; row = next) {
        if (++count > 16) return false;
        next = strchr(row, '^');
        if (next) *next++ = '\0';
        char *parts[5] = {row};  /* exchange, code, name, initials, type */
        for (unsigned i = 1; i < 5; ++i) {
            char *sep = strchr(parts[i - 1], '~');
            if (!sep) return false;
            *sep = '\0';
            parts[i] = sep + 1;
        }
        const char *market = parts[0], *code = parts[1], *type = parts[4];
        bool sh = !strcmp(market, "sh");
        if (!sh && strcmp(market, "sz")) continue;
        if (strlen(code) != 6 || !digits_only(code)) continue;
        asset_kind_t kind;
        if ((!strcmp(type, "GP-A") || !strcmp(type, "GP-A-KCB")) && a_share(sh, code)) kind = ASSET_STOCK;
        else if (!strcmp(type, "ZS")) kind = ASSET_INDEX;
        else if (!strcmp(type, "ETF") && etf_code(sh, code)) kind = ASSET_ETF;
        else continue;
        add_candidate(query, out, market, code, parts[2], kind);
    }
    return true;
}

bool lookup_parse_candidates(lookup_source_t source, char *body, size_t length,
                             const lookup_query_t *query, dash_search_result_t *out)
{
    if (!out) return false;
    out->count = 0;
    if (!query || (source != LOOKUP_EASTMONEY && source != LOOKUP_TENCENT)) return false;
    size_t limit = source == LOOKUP_EASTMONEY ? LOOKUP_EASTMONEY_BYTES : LOOKUP_TENCENT_BYTES;
    if (!body || !length || length > limit || body[length] != '\0') return false;
    if (source == LOOKUP_TENCENT) {
        static const char prefix[] = "v_hint=";
        if (length <= sizeof(prefix) - 1 || memcmp(body, prefix, sizeof(prefix) - 1)) return false;
        body += sizeof(prefix) - 1;
        length -= sizeof(prefix) - 1;
        while (length && (body[length - 1] == '\r' || body[length - 1] == '\n' || body[length - 1] == ' ')) --length;
        if (length && body[length - 1] == ';') --length;
        if (length < 2 || *body != '"' || body[length - 1] != '"') return false;
        body[length] = '\0';
    }
    if (!bounded_json(body, length)) return false;
    cJSON *root = cJSON_ParseWithLengthOpts(body, length + 1, NULL, true);
    if (!root) return false;
    bool ok = source == LOOKUP_EASTMONEY ? eastmoney_rows(root, query, out) :
                                          tencent_rows(cJSON_GetStringValue(root), query, out);
    cJSON_Delete(root);
    if (!ok) out->count = 0;
    return ok;
}

/* Small offline directory, never populated from a user's watchlist. The names and
 * markets are public suggestion records (2026-12-02) and the project's three indices. */
static const struct { const char *symbol, *name, *initials, *pinyin; asset_kind_t kind; } directory[] = {
    {"sz300750", "宁德时代", "ndsd", "ningdeshidai", ASSET_STOCK},
    {"sh600519", "贵州茅台", "gzmt", "guizhoumaotai", ASSET_STOCK},
    {"sz000001", "平安银行", "payh", "pinganyinhang", ASSET_STOCK},
    {"sz001359", "平安电工", "padg", "pingandiangong", ASSET_STOCK},
    {"sh601318", "中国平安", "zgpa", "zhongguopingan", ASSET_STOCK},
    {"sh000001", "上证指数", "szzs", "shangzhengzhishu", ASSET_INDEX},
    {"sz399001", "深证成指", "szcz", "shenzhengchengzhi", ASSET_INDEX},
    {"sz399006", "创业板指", "cybz", "chuangyebanzhi", ASSET_INDEX},
    {"sh000300", "沪深300", "hs300", "hushen300", ASSET_INDEX},
    {"sz399300", "沪深300", "hs300", "hushen300", ASSET_INDEX},
    {"sh510300", "沪深300ETF华泰柏瑞", "hs300etfhtbr", "hushen300etfhuataibairui", ASSET_ETF},
    {"sz159919", "沪深300ETF嘉实", "hs300etfjs", "hushen300etfjiashi", ASSET_ETF},
    {"sh113052", "兴业转债", "xyzz", "xingyezhuanzhai", ASSET_BOND},
    {"sz127099", "盛航转债", "shzz", "shenghangzhuanzhai", ASSET_BOND},
    {"sh688981", "中芯国际", "zxgj", "zhongxinguoji", ASSET_STOCK},
};

void lookup_local_candidates(const lookup_query_t *query, dash_search_result_t *out)
{
    out->count = 0;
    for (size_t i = 0; i < sizeof(directory) / sizeof(directory[0]); ++i) {
        if (!query->numeric && !contains_folded(directory[i].name, query->text) &&
            !contains_folded(directory[i].initials, query->text) && !contains_folded(directory[i].pinyin, query->text)) continue;
        const char *symbol = directory[i].symbol;
        const char *market = symbol[1] == 'h' ? "sh" : "sz";
        add_candidate(query, out, market, symbol + 2, directory[i].name, directory[i].kind);
    }
}
