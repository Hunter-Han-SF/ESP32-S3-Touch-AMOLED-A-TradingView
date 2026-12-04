#pragma once

#include <float.h>
#include <math.h>
#include <string.h>
#include "dashboard.h"

typedef struct {
    char symbol[10];
    int64_t shares, cost_milli;
    time_t updated_at, asof;
    double price, previous;
} valuation_row_t;

typedef struct {
    int count;
    int64_t cash_cent;
    valuation_row_t rows[DASH_POS_MAX];
} valuation_book_t;

typedef struct {
    uint64_t quotes;
    uint32_t portfolio;
} valuation_version_t;

/* Check both generations and, on a miss, copy just the valuation fields under one store lock. */
bool dash_valuation_read(valuation_version_t *version, bool force, valuation_book_t *book);

typedef struct {
    int64_t day; /* 0 selects the most recent source day on closures or before clock sync */
    bool preopen;
} valuation_session_t;

static inline valuation_session_t valuation_session(time_t now, const char *stage)
{
    bool trading = now >= 1577836800 && strcmp(stage, "休市") && strcmp(stage, "日历待更新") && strcmp(stage, "待校时");
    return (valuation_session_t){.day = trading ? (now + 28800) / 86400 : 0, .preopen = !strcmp(stage, "开市前")};
}

typedef struct {
    double market_value_cent, pnl_cent, today_pnl_cent;
    double pnl_bp, today_bp, weight_bp; /* NAN for undefined ratios. Zero is a valid result. */
    int quoted;
    time_t asof;
    bool today_valid, estimated;
    double item_pnl_cent[DASH_POS_MAX]; /* NAN when unquoted */
} portfolio_summary_t;

/* Express market prices in the same unit as stored cost (0.0001 CNY). Decimal feeds can land
 * one ULP either side of an integral tick. Retain additional precision when a feed has it. */
static inline double valuation_ticks(double price)
{
    double ticks = price * DASH_COST_SCALE;
    double nearest = round(ticks);
    return fabs(ticks - nearest) <= fabs(ticks) * DBL_EPSILON ? nearest : ticks;
}

static inline double valuation_bp(double change, double base)
{
    return base > 0 ? round((change / base) * 10000.0) : NAN;
}

/* Sum in cost ticks, then round each displayed monetary amount once, to the nearest cent.
 * The accumulators have the same range as the feed's doubles. A 30-row legal book can exceed
 * int64 in cost ticks and returns on very small costs can exceed int64 in basis points. */
static inline void portfolio_summary(const valuation_book_t *book, valuation_session_t session, portfolio_summary_t *out)
{
    *out = (portfolio_summary_t){0};
    for (int i = 0; i < book->count; ++i) {
        const valuation_row_t *r = &book->rows[i];
        if (isfinite(r->price) && r->price > 0 && r->asof > out->asof) out->asof = r->asof;
    }
    int64_t day = session.day ? session.day : (out->asof + 28800) / 86400;
    int stale = 0, daily = 0;
    double mv = 0, pnl = 0, day_pnl = 0, positive_cost = 0, prev_base = 0;
    double cash = (double)book->cash_cent * 100.0;
    for (int i = 0; i < book->count; ++i) {
        const valuation_row_t *r = &book->rows[i];
        out->item_pnl_cent[i] = NAN;
        if (!isfinite(r->price) || r->price <= 0) continue;
        double price = valuation_ticks(r->price);
        double value = price * r->shares;
        if (!isfinite(value)) continue; /* Unrepresentable monetary values cannot be quoted in JSON. */
        double gain = (price - r->cost_milli) * r->shares;
        mv += value;
        pnl += gain;
        if (r->cost_milli > 0) positive_cost += (double)r->cost_milli * r->shares;
        out->item_pnl_cent[i] = round(gain / 100.0);
        ++out->quoted;
        if (session.preopen || (r->asof + 28800) / 86400 != day) {
            ++stale;
        } else if (isfinite(r->previous) && r->previous > 0) {
            double previous = valuation_ticks(r->previous);
            day_pnl += (price - previous) * r->shares;
            prev_base += previous * r->shares;
            ++daily;
            int64_t changed = (int64_t)r->updated_at + 28800;
            if (r->updated_at > 0 && changed / 86400 == day && changed % 86400 >= 9 * 3600 + 15 * 60)
                out->estimated = true;
        }
    }
    out->market_value_cent = round(mv / 100.0);
    out->pnl_cent = round(pnl / 100.0);
    out->today_pnl_cent = round(day_pnl / 100.0);
    out->today_valid = daily || (out->quoted && stale == out->quoted);
    out->pnl_bp = valuation_bp(pnl, positive_cost);
    out->today_bp = out->today_valid ? valuation_bp(day_pnl, prev_base + cash) : NAN;
    out->weight_bp = cash > 0 && out->quoted ? valuation_bp(mv, mv + cash) : NAN;
}
