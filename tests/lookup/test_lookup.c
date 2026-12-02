#include "lookup_parse.h"
#include "mock_sdk.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#define EAST "https://searchapi.eastmoney.com/api/suggest/get?type=14&count=16&input="
#define TENCENT "https://smartbox.gtimg.cn/s3/?v=2&t=all&q="
#define NING "%E5%AE%81%E5%BE%B7"
#define EMPTY "{\"QuotationCodeTable\":{\"Status\":0,\"TotalCount\":0,\"Data\":null}}"
#define TABLE(rows, total) "{\"QuotationCodeTable\":{\"Status\":0,\"TotalCount\":" total ",\"Data\":[" rows "]}}"
#define ROW(m, c, n, cat, type) "{\"MktNum\":\"" m "\",\"QuoteID\":\"" m "." c "\",\"Code\":\"" c "\",\"Name\":\"" n "\",\"Classify\":\"" cat "\",\"SecurityType\":\"" type "\"}"
#define BANK ROW("0", "000001", "平安银行", "AStock", "2")
#define SH_INDEX ROW("1", "000001", "上证指数", "Index", "5")
#define NING_STOCK ROW("0", "300750", "宁德时代", "AStock", "2")
#define SMART_NING "v_hint=\"sz~300750~\\u5b81\\u5fb7\\u65f6\\u4ee3~ndsd~GP-A^hk~03750~\\u5b81\\u5fb7\\u65f6\\u4ee3~ndsd~GP\"\n"

static const char mixed[] = TABLE(
    BANK "," SH_INDEX "," BANK "," ROW("116", "03750", "宁德时代", "HK", "6") ","
    ROW("0", "835688", "平安环保", "NEEQ", "10") "," ROW("0", "121538", "平安广河", "Bond", "16") ","
    ROW("0", "180201", "平安广州广河REIT", "Fund", "8") "," ROW("1", "501099", "平安新兴产业LOF", "Fund", "8") ","
    ROW("1", "510300", "沪深300ETF华泰柏瑞", "Fund", "8") "," ROW("0", "159919", "沪深300ETF嘉实", "Fund", "8") ","
    ROW("1", "113052", "兴业转债", "Bond", "21") "," ROW("0", "127099", "盛航转债", "Bond", "16") ","
    ROW("1", "688981", "中芯国际", "23", "25") "," ROW("0", "899050", "北证50", "34", "5"), "14");

static void expect_item(const dash_search_result_t *out, size_t i, const char *symbol, const char *name, asset_kind_t kind)
{
    assert(i < out->count);
    assert(!strcmp(out->items[i].symbol, symbol));
    assert(!strcmp(out->items[i].name, name));
    assert(out->items[i].kind == kind);
}

static bool parse(lookup_source_t source, const char *query, const char *body, dash_search_result_t *out)
{
    lookup_query_t parsed;
    assert(lookup_prepare_query(query, &parsed));
    size_t length = strlen(body);
    char *copy = malloc(length + 1);
    assert(copy);
    memcpy(copy, body, length + 1);
    bool ok = lookup_parse_candidates(source, copy, length, &parsed, out);
    free(copy);
    return ok;
}

static void input_and_directory(void)
{
    mock_begin();
    dash_search_result_t out;
    const char *bad[] = {NULL, "", " 　", "x\r\n", "a\x7f", "\xc0\xaf", "\xed\xa0\x80", "\xe5\xae",
                         "\xf4\x90\x80\x80", "\xe2\x80\xae", "0000000.SZ", "sh1234567",
                         "0123456789012345678901234567890123456789012345678"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        out.count = 7;
        assert(dash_lookup_search(bad[i], true, &out) == DASH_SEARCH_INVALID && !out.count);
    }
    assert(dash_lookup_search("宁德", true, NULL) == DASH_SEARCH_INVALID);
    lookup_query_t q;
    char url[LOOKUP_URL_BYTES];
    assert(lookup_prepare_query(" 　宁德&x=#%/+\"　", &q));
    lookup_build_url(LOOKUP_EASTMONEY, &q, url);
    assert(!strcmp(url, EAST NING "%26x%3D%23%25%2F%2B%22"));
    char edge[DASH_SEARCH_QUERY_BYTES + 1];
    memset(edge, '%', sizeof(edge) - 1); edge[sizeof(edge) - 1] = 0;
    assert(lookup_prepare_query(edge, &q)); lookup_build_url(LOOKUP_EASTMONEY, &q, url);
    assert(strlen(url) == strlen(EAST) + 3 * DASH_SEARCH_QUERY_BYTES);
    assert(dash_lookup_search("000001", false, &out) == DASH_SEARCH_LOCAL && out.count == 2);
    expect_item(&out, 0, "sz000001", "平安银行", ASSET_STOCK);
    expect_item(&out, 1, "sh000001", "上证指数", ASSET_INDEX);
    assert(dash_lookup_search("SH.000001", false, &out) == DASH_SEARCH_LOCAL && out.count == 1);
    expect_item(&out, 0, "sh000001", "上证指数", ASSET_INDEX);
    assert(dash_lookup_search("000001.SZ", false, &out) == DASH_SEARCH_LOCAL && out.count == 1);
    expect_item(&out, 0, "sz000001", "平安银行", ASSET_STOCK);
    assert(dash_lookup_search("sz3007", false, &out) == DASH_SEARCH_LOCAL && out.count == 1);
    assert(dash_lookup_search("平安", false, &out) == DASH_SEARCH_LOCAL && out.count == 3);
    assert(dash_lookup_search("MAOTAI", false, &out) == DASH_SEARCH_LOCAL && out.count == 1);
    expect_item(&out, 0, "sh600519", "贵州茅台", ASSET_STOCK);
    assert(dash_lookup_search("NdSD", false, &out) == DASH_SEARCH_LOCAL && out.count == 1);
    expect_item(&out, 0, "sz300750", "宁德时代", ASSET_STOCK);
    assert(dash_lookup_search("沪深300", false, &out) == DASH_SEARCH_LOCAL && out.count == 4);
    assert(dash_lookup_search("SHZZ", false, &out) == DASH_SEARCH_LOCAL && out.count == 1);
    expect_item(&out, 0, "sz127099", "盛航转债", ASSET_BOND);
    assert(dash_lookup_search("不存在的证券", false, &out) == DASH_SEARCH_UNAVAILABLE && !out.count);
    mock_finished();
}

static void provider_records(void)
{
    dash_search_result_t out;
    assert(parse(LOOKUP_EASTMONEY, "平安", mixed, &out) && out.count == 7);
    expect_item(&out, 0, "sz000001", "平安银行", ASSET_STOCK);
    expect_item(&out, 1, "sh000001", "上证指数", ASSET_INDEX);
    expect_item(&out, 2, "sh510300", "沪深300ETF华泰柏瑞", ASSET_ETF);
    expect_item(&out, 3, "sz159919", "沪深300ETF嘉实", ASSET_ETF);
    expect_item(&out, 4, "sh113052", "兴业转债", ASSET_BOND);
    expect_item(&out, 5, "sz127099", "盛航转债", ASSET_BOND);
    expect_item(&out, 6, "sh688981", "中芯国际", ASSET_STOCK);
    assert(parse(LOOKUP_EASTMONEY, "000001", mixed, &out) && out.count == 2);
    assert(parse(LOOKUP_EASTMONEY, "SZ000001", mixed, &out) && out.count == 1);
    expect_item(&out, 0, "sz000001", "平安银行", ASSET_STOCK);
    assert(parse(LOOKUP_EASTMONEY, "没结果", EMPTY, &out) && !out.count);
    assert(parse(LOOKUP_EASTMONEY, "没结果", TABLE("", "0"), &out) && !out.count);
    const char *bad_rows = TABLE(
        "{\"MktNum\":\"1\",\"QuoteID\":\"0.000001\",\"Code\":\"000001\",\"Name\":\"上证指数\",\"Classify\":\"Index\",\"SecurityType\":\"5\"},"
        ROW("1", "900001", "B股", "AStock", "1") "," ROW("0", "920001", "北交所", "AStock", "2") ","
        ROW("1", "113052", "普通债券", "Bond", "21") "," ROW("1", "510300", "ETF联接", "Fund", "8") ","
        ROW("0", "300750", "\\u202e", "AStock", "2") "," ROW("0", "300750", "\xff", "AStock", "2"), "7");
    assert(parse(LOOKUP_EASTMONEY, "平安", bad_rows, &out) && !out.count);
    const char *bad[] = {"{}", "<html>error</html>", "{\"QuotationCodeTable\":{\"Status\":1}}", EMPTY "x",
                         TABLE(BANK ",null", "2"), TABLE(BANK, "0"), TABLE("", "1"), "\x01" EMPTY,
                         TABLE("{\"Code\":\"000001\",\"Name\":\"平安银行\",\"Classify\":\"AStock\"}", "1"),
                         "{\"QuotationCodeTable\":{\"Status\":0,\"Data\":null,\"TotalCount\":1}}",
                         TABLE(ROW("0", "000001", "a\\u0000b", "AStock", "2"), "1"),
                         "[[[[[[[0]]]]]]]"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        out.count = 3;
        assert(!parse(LOOKUP_EASTMONEY, "平安", bad[i], &out) && !out.count);
    }
    char many[1600];
    size_t n = 0;
    many[n++] = '[';
    for (int i = 0; i < 500; ++i) { many[n++] = '0'; many[n++] = ','; }
    many[n - 1] = ']'; many[n] = 0;
    assert(!parse(LOOKUP_EASTMONEY, "x", many, &out));
    assert(parse(LOOKUP_TENCENT, "ningdeshidai", SMART_NING, &out) && out.count == 1);
    expect_item(&out, 0, "sz300750", "宁德时代", ASSET_STOCK);
    assert(parse(LOOKUP_TENCENT, "zzzzqz900", "v_hint=\"N\"\r\n", &out) && !out.count);
    const char *smart = "v_hint=\"sh~000300~沪深300~hs300~ZS^sz~399300~沪深300~hs300~ZS^sh~510300~沪深300ETF华泰柏瑞~hs300etfhtbr~ETF^sz~160706~沪深300LOF~hs300lof~LOF^sh~688981~中芯国际~zxgj~GP-A-KCB\";\r\n";
    assert(parse(LOOKUP_TENCENT, "hs300", smart, &out) && out.count == 4);
    expect_item(&out, 0, "sh000300", "沪深300", ASSET_INDEX);
    expect_item(&out, 1, "sz399300", "沪深300", ASSET_INDEX);
    expect_item(&out, 2, "sh510300", "沪深300ETF华泰柏瑞", ASSET_ETF);
    expect_item(&out, 3, "sh688981", "中芯国际", ASSET_STOCK);
    assert(!parse(LOOKUP_TENCENT, "x", "v_hint=\"sh~000001~指数~szzs~ZS^broken\"", &out) && !out.count);
    assert(!parse(LOOKUP_TENCENT, "x", "v_hint=\"N\";another()", &out));
    assert(!parse(LOOKUP_TENCENT, "x", "v_hint=\"\\u0000\"", &out));
    assert(!parse(LOOKUP_TENCENT, "x", "v_hint=\"\\ud800\"", &out));
    const char *capped = TABLE(
        ROW("1", "000300", "沪深300", "Index", "5") "," ROW("0", "399300", "沪深300", "Index", "5") ","
        ROW("1", "510300", "沪深300ETF华泰柏瑞", "Fund", "8") "," ROW("0", "159330", "沪深300ETF东财", "Fund", "8") ","
        ROW("1", "510310", "沪深300ETF易方达", "Fund", "8") "," ROW("0", "159238", "沪深300增强ETF景顺", "Fund", "8") ","
        ROW("0", "159300", "沪深300ETF富国", "Fund", "8") "," ROW("0", "159393", "沪深300ETF万家", "Fund", "8") ","
        ROW("0", "159673", "沪深300ETF鹏华", "Fund", "8"), "9");
    assert(parse(LOOKUP_EASTMONEY, "沪深300", capped, &out) && out.count == DASH_SEARCH_MAX);
    expect_item(&out, 7, "sz159393", "沪深300ETF万家", ASSET_ETF);
}

static void provider_routing(void)
{
    dash_search_result_t out;
    mock_begin();
    mock_reply(EAST NING, TABLE(NING_STOCK, "1"))->declared = 0; /* chunked */
    assert(dash_lookup_search("宁德", true, &out) == DASH_SEARCH_OK && out.count == 1);
    expect_item(&out, 0, "sz300750", "宁德时代", ASSET_STOCK);
    mock_reply(TENCENT "ningdeshidai", SMART_NING);
    assert(dash_lookup_search("NingDeShiDai", true, &out) == DASH_SEARCH_OK && out.count == 1);
    mock_reply(TENCENT "xyzz", "v_hint=\"N\"");
    mock_reply(EAST "xyzz", TABLE(ROW("1", "113052", "兴业转债", "Bond", "21"), "1"));
    assert(dash_lookup_search("xyzz", true, &out) == DASH_SEARCH_OK && out.count == 1);
    mock_reply(EAST "000001", mixed);
    assert(dash_lookup_search("sh000001", true, &out) == DASH_SEARCH_OK && out.count == 1);
    expect_item(&out, 0, "sh000001", "上证指数", ASSET_INDEX);
    mock_finished();
    mock_begin();
    mock_reply(EAST "999998", EMPTY);
    assert(dash_lookup_search("999998", true, &out) == DASH_SEARCH_OK && !out.count);
    mock_reply(TENCENT "zzzzqz900", "v_hint=\"N\""); mock_reply(EAST "zzzzqz900", EMPTY);
    assert(dash_lookup_search("zzzzqz900", true, &out) == DASH_SEARCH_OK && !out.count);
    mock_reply(TENCENT "xingyezhuanzhai", "v_hint=\"N\""); mock_reply(EAST "xingyezhuanzhai", EMPTY);
    assert(dash_lookup_search("xingyezhuanzhai", true, &out) == DASH_SEARCH_LOCAL && out.count == 1);
    mock_finished();
    mock_begin();
    mock_reply(EAST NING, "forbidden")->status = 403;
    mock_reply(TENCENT NING, SMART_NING);
    assert(dash_lookup_search("宁德", true, &out) == DASH_SEARCH_OK && out.count == 1);
    mock_reply(EAST NING, "")->open_error = true;
    mock_reply(TENCENT NING, "")->open_error = true;
    assert(dash_lookup_search("宁德", true, &out) == DASH_SEARCH_LOCAL && out.count == 1);
    mock_reply(EAST "999998", "redirect")->status = 302;
    mock_reply(TENCENT "999998", "v_hint=\"N\"");
    assert(dash_lookup_search("999998", true, &out) == DASH_SEARCH_UNAVAILABLE && !out.count);
    mock_finished();
}

static void transport_limits(void)
{
    char large[LOOKUP_EASTMONEY_BYTES + 2];
    memset(large, ' ', sizeof(large));
    memcpy(large, EMPTY, strlen(EMPTY));
    large[sizeof(large) - 1] = 0;
    dash_search_result_t out;
    for (int i = 0; i < 9; ++i) {
        mock_begin();
        struct mock_response *r = mock_reply(EAST "999998", EMPTY);
        switch (i) {
        case 0: r->declared = LOOKUP_EASTMONEY_BYTES + 1; break;
        case 1: r->declared = 0; r->body = large; r->bytes = LOOKUP_EASTMONEY_BYTES + 1; break;
        case 2: r->complete = false; break;
        case 3: ++r->declared; break;
        case 4: r->read_error = true; break;
        case 5: r->declared = -1; break;
        case 6: r->body = "{}\0more"; r->declared = r->bytes = 7; break;
        case 7: r->step_us = 1000000; break;
        case 8: r->status = 429; break;
        }
        mock_reply(TENCENT "999998", "")->open_error = true;
        assert(dash_lookup_search("999998", true, &out) == DASH_SEARCH_UNAVAILABLE && !out.count);
        mock_finished();
    }
    mock_begin();
    struct mock_response *r = mock_reply(EAST "999998", large);
    r->bytes = LOOKUP_EASTMONEY_BYTES; r->declared = 0;
    assert(dash_lookup_search("999998", true, &out) == DASH_SEARCH_OK && !out.count);
    mock_finished();
    mock_begin();
    mock_fail_task();
    assert(dash_lookup_search("宁德", true, &out) == DASH_SEARCH_LOCAL);
    mock_fail_semaphore();
    assert(dash_lookup_search("999998", true, &out) == DASH_SEARCH_UNAVAILABLE);
    mock_hold_worker();
    int64_t start = esp_timer_get_time();
    assert(dash_lookup_search("999998", true, &out) == DASH_SEARCH_UNAVAILABLE && esp_timer_get_time() - start == 4500000);
    assert(dash_lookup_search("宁德", true, &out) == DASH_SEARCH_LOCAL && out.count == 1);
    mock_run_held_worker();
    expect_item(&out, 0, "sz300750", "宁德时代", ASSET_STOCK); /* Late result cannot alias out. */
    mock_reply(EAST "999998", EMPTY);
    assert(dash_lookup_search("999998", true, &out) == DASH_SEARCH_OK && !out.count);
    mock_finished();
}

static void exact_preview(void)
{
    char hex[129]; double price; time_t asof;
    mock_begin();
    assert(!dash_lookup("bad", hex, &price, &asof) && !hex[0] && isnan(price) && !asof);
    char quote[384] = "v_sh600519=\"";
    for (int i = 0; i < 38; ++i) {
        const char *field = i == 1 ? "\xb9\xf3\xd6\xdd\xc3\xa9\xcc\xa8" : i == 2 ? "600519" :
                            i == 3 ? "1500.5" : i == 30 ? "20240102151500" : "1";
        if (i) strcat(quote, "~");
        strcat(quote, field);
    }
    strcat(quote, "\";\n");
    mock_reply("https://qt.gtimg.cn/q=sh600519", quote);
    assert(dash_lookup("sh600519", hex, &price, &asof) && !strcmp(hex, "b9f3d6ddc3a9cca8") && price == 1500.5 && asof > 0);
    mock_reply("https://qt.gtimg.cn/q=sz000001", quote);
    assert(!dash_lookup("sz000001", hex, &price, &asof) && !hex[0] && isnan(price) && !asof);
    mock_finished();
}

/* For --live the Python driver supplies only a fixed public term and its bounded HTTPS reply. */
static int fixture_command(const char *action, const char *provider)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    lookup_source_t source = !strcmp(provider, "eastmoney") ? LOOKUP_EASTMONEY : LOOKUP_TENCENT;
    char text[DASH_SEARCH_QUERY_BYTES + 2];
    if (!fgets(text, sizeof(text), stdin)) return 1;
    text[strcspn(text, "\r\n")] = 0;
    lookup_query_t q;
    if (!lookup_prepare_query(text, &q)) return 1;
    if (!strcmp(action, "url")) {
        char url[LOOKUP_URL_BYTES]; lookup_build_url(source, &q, url); puts(url); return 0;
    }
    char body[LOOKUP_EASTMONEY_BYTES + 2];
    size_t n = fread(body, 1, sizeof(body) - 1, stdin);
    body[n] = 0;
    dash_search_result_t out;
    if (!lookup_parse_candidates(source, body, n, &q, &out)) return 1;
    for (size_t i = 0; i < out.count; ++i) printf("%s\t%d\t%s\n", out.items[i].symbol, (int)out.items[i].kind, out.items[i].name);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3) return fixture_command(argv[1], argv[2]);
    input_and_directory(); puts("PASS  UTF-8, encoding, exchange-qualified codes and offline directory");
    provider_records(); puts("PASS  provider schemas, categories, duplicates, malformed data and limits");
    provider_routing(); puts("PASS  public search API, source selection, fallback and empty results");
    transport_limits(); puts("PASS  TLS policy, framing, deadlines, worker ownership and recovery");
    exact_preview(); puts("PASS  legacy exact-symbol preview, quote validation and GB18030 name bytes");
    return 0;
}
