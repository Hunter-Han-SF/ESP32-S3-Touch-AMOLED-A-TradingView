#pragma once

#include "dashboard.h"

#define MARKET_BODY_LIMIT (48 * 1024)
#define MARKET_SECTOR_BODY_LIMIT (8 * 1024)
#define MARKET_SECTOR_ROW_LIMIT 32 /* input safety limit; at most DASH_SECTOR_MAX are published */

typedef enum {
    MARKET_NO_TIME, MARKET_UNKNOWN_YEAR, MARKET_HOLIDAY, MARKET_PREOPEN,
    MARKET_OPEN_AUCTION, MARKET_WAIT_OPEN, MARKET_MORNING, MARKET_LUNCH,
    MARKET_AFTERNOON, MARKET_CLOSE_AUCTION, MARKET_REGULAR_CLOSE,
    MARKET_WAIT_AFTER, MARKET_AFTER_HOURS, MARKET_CLOSED,
} market_session_t;

bool market_symbol_valid(const char *symbol);
market_session_t market_session(time_t utc, const security_t *detail);
const char *market_session_name(market_session_t session);
/* China midnight of the most recent exchange day whose minute session has opened, or 0. */
time_t market_minute_day(time_t utc);
/* Sample sorted, validated minute rows for this exact trading day, retaining both endpoints. */
bool market_chart_spark(const chart_t *chart, time_t day, dash_watch_spark_t *out);
/* Parse one complete assignment in place; only the requested symbol may match. */
bool market_quote_parse(char *line, bool sina, const security_t *security, time_t fetched, quote_t *out);
/* NUL-terminated body, length excludes NUL. On failure discard the output. */
bool market_chart_parse(const char *body, size_t length, const security_t *security,
                        chart_period_t period, time_t fetched, chart_t *out);
/* Exact byte span. Invalid envelopes, oversized input and zero usable rows yield an empty output. */
bool market_sector_parse(const char *body, size_t length, time_t fetched, sector_snapshot_t *out);
