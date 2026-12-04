#include <assert.h>
#include <stdio.h>
#include "portfolio_summary.h"

static const time_t open = 1796176800; /* China local time 2026-12-02 10:00 */
static valuation_book_t book;
static portfolio_summary_t totals(time_t now, const char *stage)
{
    portfolio_summary_t sum;
    portfolio_summary(&book, valuation_session(now, stage), &sum);
    return sum;
}

static void values(void)
{
    book = (valuation_book_t){.count = 3, .cash_cent = 5000000};
    book.rows[0] = (valuation_row_t){.price=1481.06, .previous=1465.30, .shares=100, .cost_milli=14523000, .asof=open};
    book.rows[1] = (valuation_row_t){.price=4.159, .previous=4.216, .shares=1000, .cost_milli=42100, .asof=open};
    book.rows[2] = (valuation_row_t){.shares=1, .cost_milli=-1234}; /* Missing quote */
    portfolio_summary_t s = totals(open, "连续竞价");
    assert(s.quoted == 2 && !s.estimated && s.today_valid && s.asof == open);
    assert(s.market_value_cent == 15226500 && s.pnl_cent == 282500 && s.pnl_bp == 189);
    assert(s.today_pnl_cent == 151900 && s.today_bp == 76 && s.weight_bp == 7528);
    assert(s.item_pnl_cent[0] == 287600 && s.item_pnl_cent[1] == -5100 && isnan(s.item_pnl_cent[2]));
    book.rows[0].updated_at = open - 1800; /* 09:30 */
    assert(totals(open, "连续竞价").estimated);
    book.rows[0].asof -= 86400;
    s = totals(open, "连续竞价");
    assert(!s.estimated && s.today_pnl_cent == -5700 && s.pnl_cent == 282500);
    book.rows[1].asof -= 86400;
    s = totals(open, "连续竞价");
    assert(s.today_valid && s.today_pnl_cent == 0 && s.today_bp == 0);
    s = totals(open, "休市");
    assert(s.today_valid && s.today_pnl_cent == 151900);
    s = totals(open, "开市前");
    assert(s.today_valid && s.today_pnl_cent == 0 && !s.estimated);
}

static void rounding_and_rates(void)
{
    book = (valuation_book_t){.count=2};
    book.rows[0] = (valuation_row_t){.price=1.2345, .shares=1, .cost_milli=12395, .asof=open};
    book.rows[1] = book.rows[0];
    portfolio_summary_t s = totals(open, "连续竞价");
    assert(s.item_pnl_cent[0] == -1 && s.item_pnl_cent[1] == -1 && s.pnl_cent == -1);
    assert(s.market_value_cent == 247 && isnan(s.weight_bp)); /* round after adding the two positions */
    assert(s.pnl_bp == -40 && !s.today_valid && isnan(s.today_bp));
    book.count = 1;
    book.rows[0] = (valuation_row_t){.price=100001.5, .previous=100001.5, .shares=1, .cost_milli=1, .asof=open};
    s = totals(open, "连续竞价");
    assert(s.quoted == 1 && s.market_value_cent == 10000150 && s.pnl_bp == 10000149990000.0);
    assert(s.today_valid && s.today_pnl_cent == 0 && s.today_bp == 0);
    book.rows[0].cost_milli = 1000015000;
    s = totals(open, "连续竞价");
    assert(s.pnl_bp == 0 && s.pnl_cent == 0);
    book.rows[0].cost_milli = -1;
    assert(isnan(totals(open, "连续竞价").pnl_bp));
    book.rows[0].price = NAN;
    s = totals(open, "连续竞价");
    assert(!s.quoted && !s.today_valid && !s.asof && isnan(s.pnl_bp) && isnan(s.item_pnl_cent[0]));
    book.count = 0;
    assert(!totals(open, "连续竞价").quoted);
}

static void max_book(void)
{
    book = (valuation_book_t){.count=DASH_POS_MAX, .cash_cent=DASH_CASH_MAX};
    for (int i = 0; i < book.count; ++i)
        book.rows[i] = (valuation_row_t){.price=999999.9990, .previous=999999.9990, .shares=DASH_SHARES_MAX,
                                        .cost_milli=DASH_COST_MAX, .asof=open};
    portfolio_summary_t s = totals(open, "连续竞价");
    assert(s.quoted == 30 && s.pnl_cent == 0 && s.today_pnl_cent == 0 && s.pnl_bp == 0);
    assert(fabs(s.market_value_cent / 299999999700000000.0 - 1) < 1e-14);
}

int main(void)
{
    values(); rounding_and_rates(); max_book();
    puts("Portfolio valuation, trading sessions, cent rounding and extreme returns passed");
}
