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

int main(void)
{
    test_sessions();
    test_quotes();
    test_charts();
    puts("Market provider, chart and China-session fixtures passed");
    return 0;
}
