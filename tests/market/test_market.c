#include "market_parse.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const time_t midnight = 1796140800; /* 2026-12-02 00:00 China Standard Time */
static const time_t fetched = 1796202000;
static const security_t etf = {"sh510300", "ETF", ASSET_ETF};
static const security_t bond = {"sh113050", "Bond", ASSET_BOND};
static chart_t chart;

static void test_sessions(void)
{
    assert(market_session(0, NULL) == MARKET_NO_TIME);
    assert(market_session(1799026200, NULL) == MARKET_UNKNOWN_YEAR); /* 2027 */
    assert(market_session(1771810200, NULL) == MARKET_HOLIDAY); /* Chinese New Year */
    assert(market_session(1772242200, NULL) == MARKET_HOLIDAY); /* make-up Saturday */
    assert(market_session(1790818200, NULL) == MARKET_HOLIDAY); /* National Day */
    const int minutes[] = {0,555,565,570,690,780,897,900,905,930};
    const market_session_t stages[] = {MARKET_PREOPEN,MARKET_OPEN_AUCTION,MARKET_WAIT_OPEN,MARKET_MORNING,
        MARKET_LUNCH,MARKET_AFTERNOON,MARKET_CLOSE_AUCTION,MARKET_WAIT_AFTER,MARKET_AFTER_HOURS,MARKET_CLOSED};
    for (int i = 0; i < 10; ++i) {
        assert(market_session(midnight + minutes[i] * 60, &etf) == stages[i]);
        if (i) assert(market_session(midnight + minutes[i] * 60 - 1, &etf) == stages[i - 1]);
    }
    assert(market_session(1783062600, &etf) == MARKET_REGULAR_CLOSE); /* July 3 */
    assert(market_session(1783321800, &etf) == MARKET_AFTER_HOURS); /* July 6 */
    assert(market_session(1783321800, &bond) == MARKET_REGULAR_CLOSE);

    time_t september_30 = midnight - 63 * 86400;
    assert(market_minute_day(september_30 + 7 * 86400 + 16 * 3600) == september_30);
    assert(market_minute_day(september_30 + 8 * 86400 + 9 * 3600) == september_30);
    assert(market_minute_day(september_30 + 8 * 86400 + 10 * 3600) == september_30 + 8 * 86400);
    assert(!market_minute_day(0) && !market_minute_day(1799026200));
}

static const char qt_sample[] = "v_sh510300=\"1~ETF~510300~4.151~4.159~4.156~10362572~0~0~"
    "4.150~5276~4.149~0~0~0~0~0~0~0~4.151~14~0~0~0~0~0~0~0~0~~20261202161455~-0.008~-0.19~4.168~4.128~~10362572~430200~1.85\";";
static const char sina_sample[] = "var hq_str_sh510300=\"ETF,4.156,4.159,4.151,4.168,4.128,4.150,4.151,1036257181,4301998201.000,"
    "527600,4.150,0,4.149,0,0,0,0,0,0,1400,4.151,0,0,0,0,0,0,0,0,2026-12-02,15:34:58,00\";";

static void test_quotes(void)
{
    char buf[sizeof(qt_sample) + sizeof(sina_sample)];
    quote_t q;
    strcpy(buf, qt_sample);
    assert(!market_quote_parse(buf, false, &bond, fetched, &q));
    assert(market_quote_parse(buf, false, &etf, fetched, &q));
    assert(q.price == 4.151 && q.previous == 4.159 && q.open == 4.156 && q.high == 4.168 && q.low == 4.128);
    assert(q.asof == 1796199295 && q.fetched == fetched && q.volume == 1036257200 && q.amount == 4302000000.0);
    assert(q.bid[0] == 4.150 && q.bid_size[0] == 527600 && q.ask[0] == 4.151 && q.ask_size[0] == 1400);
    assert(isnan(q.bid[1]) && isnan(q.bid_size[1]) && !strcmp(q.source, "腾讯"));
    strcpy(buf, sina_sample);
    assert(market_quote_parse(buf, true, &etf, fetched, &q));
    assert(q.price == 4.151 && q.asof == 1796196898 && q.volume == 1036257181 && q.amount == 4301998201.0);
    assert(q.bid_size[0] == 527600 && q.ask_size[0] == 1400 && !strcmp(q.source, "新浪"));
    security_t index = etf;
    index.kind = ASSET_INDEX;
    strcpy(buf, sina_sample);
    assert(market_quote_parse(buf, true, &index, fetched, &q) && isnan(q.volume) && isnan(q.ask[0]));
    strcpy(buf, qt_sample);
    memcpy(strstr(buf, "20261202"), "20260230", 8);
    assert(!market_quote_parse(buf, false, &etf, fetched, &q));
    strcpy(buf, qt_sample);
    assert(!market_quote_parse(buf, false, &etf, midnight, &q));
    strcpy(buf, qt_sample);
    memcpy(strstr(buf, "510300~"), "510301", 6);
    assert(!market_quote_parse(buf, false, &etf, fetched, &q));
    strcpy(buf, "var hq_str_sh113050=\"Bond,0,144.967,144.967,0,0,0,0,0,0,"
                "0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2026-12-02,09:00:00,03\";");
    assert(!market_quote_parse(buf, true, &bond, fetched, &q)); /* re-stamped prior close */
    strcpy(buf, sina_sample);
    buf[strlen(buf) - 1] = 0;
    assert(!market_quote_parse(buf, true, &etf, fetched, &q));
    assert(!market_symbol_valid("sh000001,") && !market_symbol_valid("sz0000") && market_symbol_valid("sz000001"));
}

static bool parse(const char *body, const security_t *s, chart_period_t period)
{
    return market_chart_parse(body, strlen(body), s, period, fetched, &chart);
}

static void test_charts(void)
{
    const char minute[] = "{\"code\":0,\"data\":{\"sh510300\":{\"data\":{\"date\":\"20261202\",\"data\":["
        "\"1300 4.12 8 32000\",\"1130 4.10 5 2050\",\"1200 4.12 6 2460\",\"1300 4.125 9 3712.5\","
        "\"1506 4.151 12 4981.2\",\"1560 4.2 20 8000\",\"0930 - 0 0\"]}}}}";
    assert(parse(minute, &etf, PERIOD_MINUTE) && !chart.adjusted && chart.count == 3);
    assert(!strcmp(chart.date, "2026-12-02") && !strcmp(chart.points[0].stamp, "1130"));
    assert(!strcmp(chart.points[1].stamp, "1300") && chart.points[1].close == 4.125 && chart.points[1].volume == 900);
    assert(chart.points[1].amount == 3712.5 && chart.points[1].amount / chart.points[1].volume == 4.125);
    assert(!strcmp(chart.points[2].stamp, "1506") && isnan(chart.points[2].open));
    assert(!parse(minute, &bond, PERIOD_MINUTE));
    assert(!market_chart_parse(minute, strlen(minute) - 1, &etf, PERIOD_MINUTE, fetched, &chart));
    assert(!market_chart_parse(minute, MARKET_BODY_LIMIT + 1, &etf, PERIOD_MINUTE, fetched, &chart));
    assert(!parse("[[[[[[[[[[[[[[[[[[[0]]]]]]]]]]]]]]]]]]]", &etf, PERIOD_DAY));
    const char single[] = "{\"code\":0,\"data\":{\"sh113050\":{\"data\":{\"date\":\"20261202\",\"data\":[\"0930 144.967 0 0\"]}}}}";
    assert(parse(single, &bond, PERIOD_MINUTE) && chart.count == 1);
    assert(isnan(chart.points[0].volume) && isnan(chart.points[0].amount));
    const char bars[] = "{\"code\":0,\"data\":{\"sh510300\":{\"qfqday\":["
        "[\"2026-12-02\",\"4.156\",\"4.151\",\"4.168\",\"4.128\",12],"
        "[\"2026-11-30\",4.1,4.112,4.13,4,7],[\"2026-11-30\",4.1,4.123,4.13,4,8],"
        "[\"2026-12-01\",7,4,5,3,1],[\"2026-11-31\",4,4,5,3,1],[\"2026-12-03\",4,4,5,3,1]],"
        "\"week\":[[\"2026-12-02\",4.1,4.2,4.3,4,12]]}}}";
    assert(parse(bars, &etf, PERIOD_DAY) && chart.count == 2 && chart.adjusted);
    assert(!strcmp(chart.date, "2026-12-02") && chart.points[0].close == 4.123 && chart.points[0].volume == 800);
    assert(isnan(chart.points[0].amount));
    assert(parse(bars, &etf, PERIOD_WEEK) && !chart.adjusted && chart.points[0].close == 4.2);
    assert(!parse(bars, &etf, PERIOD_MONTH));
}

#define SECTOR_ROW(code, name, pct, amount, stamp) \
    "{\"f12\":\"" code "\",\"f14\":\"" name "\",\"f3\":" pct ",\"f6\":" amount ",\"f124\":" stamp "}"
#define SECTOR_TABLE(rows) "{\"rc\":0,\"data\":{\"total\":496,\"diff\":[" rows "]}}"

static void test_sectors(void)
{
    /* Public clist/get response, fltt=2, np=1, fid=f6, 2026-12-03. */
    const char live[] = "{\"rc\":0,\"rt\":6,\"svr\":183120454,\"lt\":1,\"full\":1,\"dlmkts\":\"\",\"dsc\":\"0\","
        "\"data\":{\"total\":496,\"diff\":["
        SECTOR_ROW("BK1201", "电子", "0.9", "269534528324.0", "1796270913") ","
        SECTOR_ROW("BK1036", "半导体", "0.37", "130368458801.0", "1796270913") ","
        SECTOR_ROW("BK1207", "计算机", "2.0", "118493003959.0", "1796270913") ","
        SECTOR_ROW("BK1205", "机械设备", "1.19", "86314704349.0", "1796270913") ","
        SECTOR_ROW("BK1215", "通信", "1.04", "83707105948.0", "1796270913") ","
        SECTOR_ROW("BK0448", "通信设备", "0.88", "74344685949.0", "1796270913") ","
        SECTOR_ROW("BK1206", "基础化工", "2.82", "66465301132.0", "1796270913") ","
        SECTOR_ROW("BK0459", "元件", "0.38", "61629933798.0", "1796270913") ","
        SECTOR_ROW("BK1444", "IT服务Ⅲ", "1.94", "56968814376.0", "1796270913") "]}}";
    sector_snapshot_t s;
    assert(market_sector_parse(live, sizeof(live) - 1, 1796270915, &s));
    assert(s.count == DASH_SECTOR_MAX && s.asof == 1796270913 && s.fetched == 1796270915);
    assert(!strcmp(s.rows[0].name, "电子") && s.rows[0].change_pct == 0.9 && s.rows[0].turnover == 269534528324.0);
    assert(!strcmp(s.rows[8].code, "BK1444") && !strcmp(s.rows[8].name, "IT服务Ⅲ"));
    for (size_t i = 1; i < s.count; ++i) assert(s.rows[i-1].turnover > s.rows[i].turnover);

    const char mixed[] = SECTOR_TABLE(
        SECTOR_ROW("BK1000", "旧", "12", "1000", "1796201990") ","
        SECTOR_ROW("BK1001", "平", "0", "0", "1796201998") ","
        SECTOR_ROW("BK1000", "下跌", "-2.15", "415.5", "1796201999") ","
        SECTOR_ROW("BK1000", "晚到", "5", "10000", "1796201000") ","
        SECTOR_ROW("BK1002", "缺幅", "\"-\"", "500", "1796201999") ","
        SECTOR_ROW("BK1003", "负额", "2", "-2", "1796201999") ","
        SECTOR_ROW("BK1004", "未来", "2", "300", "1796202121") ","
        SECTOR_ROW("BK1005", "旧钟", "2", "300", "1234") ","
        SECTOR_ROW("BK1006", "毫秒", "2", "300", "1796201999000") ","
        SECTOR_ROW("BK1007", "小数秒", "2", "300", "1796201999.5") ","
        SECTOR_ROW("BK1008", "非有限", "1e999", "300", "1796201999") ","
        SECTOR_ROW("BK1009", "非有限", "2", "1e999", "1796201999") ","
        SECTOR_ROW("BK1010", "", "2", "300", "1796201999") ","
        SECTOR_ROW("BK1011", "\xe0\x80\x80", "2", "300", "1796201999") ","
        SECTOR_ROW("BK1012", "\x80", "2", "300", "1796201999") ","
        SECTOR_ROW("BK1013", "   ", "2", "300", "1796201999") ","
        SECTOR_ROW("BK1014", "0123456789012345678901234567890123456789012345678901234567890123", "2", "300", "1796201999") ","
        SECTOR_ROW("BK10x0", "错码", "2", "300", "1796201999") ","
        SECTOR_ROW("BK10000", "错码", "2", "300", "1796201999") ","
        "{\"f12\":\"BK0999\",\"f14\":\"缺字段\",\"f6\":300,\"f124\":1796201999},null");
    assert(market_sector_parse(mixed, sizeof(mixed) - 1, fetched, &s));
    assert(s.count == 2 && s.asof == fetched - 1 && s.rows[0].asof == fetched - 1);
    assert(!strcmp(s.rows[0].name, "下跌") && s.rows[0].change_pct == -2.15 && s.rows[0].turnover == 415.5);
    assert(!strcmp(s.rows[1].code, "BK1001") && s.rows[1].change_pct == 0 && s.rows[1].turnover == 0);

    const char overnight[] = SECTOR_TABLE(
        SECTOR_ROW("BK1000", "昨收", "1", "5000", "1796140799") ","
        SECTOR_ROW("BK1001", "上一日同码", "2", "8000", "1796140798") ","
        SECTOR_ROW("BK1002", "零时", "0", "15", "1796140800") ","
        SECTOR_ROW("BK1001", "当日", "-1", "30", "1796140812"));
    assert(market_sector_parse(overnight, sizeof(overnight) - 1, fetched, &s));
    assert(s.count == 2 && s.asof == midnight + 12 && !strcmp(s.rows[0].name, "当日"));
    assert(s.rows[0].turnover == 30 && !strcmp(s.rows[1].name, "零时") && s.rows[1].asof == midnight);
    assert(!s.rows[2].code[0]);

    char many[MARKET_SECTOR_BODY_LIMIT];
    size_t used = (size_t)sprintf(many, "{\"rc\":0,\"data\":{\"total\":496,\"diff\":[");
    for (int i = 0; i <= MARKET_SECTOR_ROW_LIMIT; ++i) {
        used += (size_t)sprintf(many + used, "%s{\"f12\":\"BK%04d\",\"f14\":\"A\",\"f3\":-1,\"f6\":%d,\"f124\":1796201999}",
                                i ? "," : "", i, i);
        memcpy(many + used, "]}}", 3); /* Parser has exactly this span, including no terminator. */
        if (i == MARKET_SECTOR_ROW_LIMIT - 1) {
            assert(market_sector_parse(many, used + 3, fetched, &s) && s.count == 9);
            for (size_t j = 0; j < s.count; ++j) assert(s.rows[j].turnover == (double)i - j);
        }
    }
    assert(!market_sector_parse(many, used + 3, fetched, &s));
    const char *bad[] = {"", "{", "null", "[]", "{\"rc\":0,\"data\":null}", SECTOR_TABLE(""), SECTOR_TABLE("{}"),
        "{\"rc\":-1,\"data\":{\"total\":1,\"diff\":[" SECTOR_ROW("BK1000","行","0","1","1796201999") "]}}",
        "{\"rc\":0,\"data\":{\"total\":0,\"diff\":[" SECTOR_ROW("BK1000","行","0","1","1796201999") "]}}",
        SECTOR_TABLE(SECTOR_ROW("BK1000","行","0","1","1796201999")) " x",
        SECTOR_TABLE(SECTOR_ROW("BK1000","A\\u0000B","0","1","1796201999")),
        SECTOR_TABLE(SECTOR_ROW("BK1000","A\\u12xx","0","1","1796201999")),
        SECTOR_TABLE(SECTOR_ROW("BK1000","行","01","1","1796201999")),
        SECTOR_TABLE(SECTOR_ROW("BK1000","行","0","1.","1796201999"))};
    for (size_t i = 0; i < sizeof(bad)/sizeof(bad[0]); ++i) {
        memset(&s, 0xa5, sizeof(s));
        assert(!market_sector_parse(bad[i], strlen(bad[i]), fetched, &s));
        assert(!s.count && !s.asof && !s.fetched && !s.rows[0].code[0]);
    }
    assert(!market_sector_parse(live, sizeof(live), 1796270915, &s)); /* embedded NUL */
    assert(!market_sector_parse(live, sizeof(live) - 2, 1796270915, &s));
    assert(!market_sector_parse(live, MARKET_SECTOR_BODY_LIMIT + 1, 1796270915, &s));
    assert(!market_sector_parse(live, sizeof(live) - 1, 0, &s));
}

int main(void)
{
    test_sessions();
    test_quotes();
    test_charts();
    test_sectors();
    puts("Market provider, chart, sector and China-session fixtures passed");
    return 0;
}
