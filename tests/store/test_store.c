#include "dashboard.h"
#include "market_parse.h"
#include "portfolio_summary.h"
#include "nvs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "%s:%d: %s failed\n", __func__, __LINE__, #condition); \
    exit(EXIT_FAILURE); \
} } while (0)

static const security_t stock = {"sz000001", "Bank", ASSET_STOCK};
static const security_t etf = {"sh510300", "ETF", ASSET_ETF};
static const security_t bond = {"sh113050", "Bond", ASSET_BOND};
static const security_t held_stock = {"sh600519", "贵州茅台", ASSET_STOCK};
static const time_t source_time = 1796176800; /* 2026-12-02 10:00:00 UTC+8 */

static dash_config_t read_config(void)
{
    dash_config_t cfg;
    dash_config_get(&cfg);
    return cfg;
}

static dash_config_t settings(void)
{
    dash_config_t cfg = {
        .revision = 2, .count = 3, .edge = EDGE_RIGHT, .mode = MODE_EDGE_PAGES,
        .edge_page = {PAGE_WATCH, PAGE_CLOCK, PAGE_MARKET, PAGE_WATCH},
        .refresh_sec = 30, .sleep_sec = 600, .brightness = 91, .source_mode = SOURCE_SINA,
        .green_up = true, .sort_by_change = true, .dim_clock = true, .power_save = POWER_SAVE_ON,
    };
    cfg.watch[0] = stock;
    cfg.watch[1] = etf;
    cfg.watch[2] = bond;
    return cfg;
}

/* Compare public fields only. Padding and unused watch slots are immaterial. */
static void expect_config(dash_config_t expected)
{
    dash_config_t got = read_config();
    if (got.revision != expected.revision) {
        fprintf(stderr, "Expected config revision %lu, read %lu\n",
                (unsigned long)expected.revision, (unsigned long)got.revision);
    }
    CHECK(got.revision == expected.revision);
    CHECK(got.count == expected.count);
    for (int i = 0; i < got.count; ++i) {
        CHECK(strcmp(got.watch[i].symbol, expected.watch[i].symbol) == 0);
        CHECK(strcmp(got.watch[i].name, expected.watch[i].name) == 0);
        CHECK(got.watch[i].kind == expected.watch[i].kind);
    }
    CHECK(got.edge == expected.edge && got.mode == expected.mode);
    CHECK(dash_orientation_mode() == expected.mode);
    for (int i = 0; i < 4; ++i) CHECK(got.edge_page[i] == expected.edge_page[i]);
    CHECK(got.refresh_sec == expected.refresh_sec && got.sleep_sec == expected.sleep_sec);
    CHECK(got.brightness == expected.brightness && got.source_mode == expected.source_mode);
    CHECK(got.green_up == expected.green_up && got.sort_by_change == expected.sort_by_change);
    CHECK(got.dim_clock == expected.dim_clock);
    CHECK(got.power_save == expected.power_save && dash_power_save_mode() == expected.power_save);
}

static dash_portfolio_t read_portfolio(void)
{
    dash_portfolio_t pf;
    dash_portfolio_get(&pf);
    return pf;
}

static dash_portfolio_t positions(void)
{
    dash_portfolio_t pf = {.revision = 2, .count = 3, .cash_cent = DASH_CASH_MAX,
                           .privacy_mask = true, .sort_mode = 3, .col_mode = 2};
    pf.items[0] = (position_t){held_stock, 135, 0, 0};
    pf.items[1] = (position_t){etf, DASH_SHARES_MAX, -12501, source_time};
    pf.items[2] = (position_t){bond, 1, DASH_COST_MAX, (time_t)4102444800LL};
    return pf;
}

static void expect_revisions(uint32_t cfg, uint32_t pf)
{
    uint32_t cfg_rev, pf_rev;
    dash_store_revisions(&cfg_rev, &pf_rev);
    CHECK(cfg_rev == cfg && pf_rev == pf);
}

static void expect_portfolio(dash_portfolio_t expected)
{
    dash_portfolio_t got = read_portfolio();
    CHECK(got.revision == expected.revision && got.count == expected.count);
    CHECK(got.cash_cent == expected.cash_cent && got.privacy_mask == expected.privacy_mask);
    CHECK(got.sort_mode == expected.sort_mode && got.col_mode == expected.col_mode);
    for (int i = 0; i < got.count; ++i) {
        const position_t *p = &got.items[i], *e = &expected.items[i];
        CHECK(!strcmp(p->security.symbol, e->security.symbol) && !strcmp(p->security.name, e->security.name));
        CHECK(p->security.kind == e->security.kind && p->shares == e->shares);
        CHECK(p->cost_milli == e->cost_milli && p->updated_at == e->updated_at);
    }
}

static void seed(void)
{
    CHECK(read_config().refresh_sec == 5);
    CHECK(read_config().power_save == POWER_SAVE_AUTO && dash_power_save_mode() == POWER_SAVE_AUTO);
    expect_portfolio((dash_portfolio_t){.revision = 1});
    expect_revisions(1, 1);
    dash_config_t cfg = settings();
    cfg.revision = 987; /* the store owns the revision */
    CHECK(dash_config_save(&cfg) == ESP_OK);
    expect_config(settings());
}

static void cas(void)
{
    dash_config_t first = read_config(), second = read_config();
    dash_config_t winner = first, loser = second;
    winner.brightness = 18;
    winner.power_save = POWER_SAVE_OFF;
    loser.power_save = POWER_SAVE_AUTO;
    loser.count = 0;
    CHECK(dash_config_replace(&first, &winner) == ESP_OK);
    CHECK(dash_config_replace(&second, &loser) == ESP_ERR_INVALID_STATE);
    winner.revision = first.revision + 1;
    expect_config(winner);
}

static void verify_cas(void)
{
    dash_config_t cfg = settings();
    ++cfg.revision;
    cfg.brightness = 18;
    cfg.power_save = POWER_SAVE_OFF;
    expect_config(cfg);
}

static void change_power_save(power_save_mode_t previous, power_save_mode_t next)
{
    dash_config_t cfg = read_config();
    CHECK(cfg.power_save == previous && dash_power_save_mode() == previous);
    cfg.power_save = next;
    CHECK(dash_config_save(&cfg) == ESP_OK);
    ++cfg.revision;
    expect_config(cfg);
}

static void change_refresh(int previous, int next)
{
    dash_config_t cfg = read_config(); /* Each step is a fresh boot. */
    CHECK(cfg.refresh_sec == previous);
    CHECK(next >= 0 && next <= UINT16_MAX);
    cfg.refresh_sec = (uint16_t)next;
    CHECK(dash_config_save(&cfg) == ESP_OK);
}

static void invalid_config(void)
{
    dash_config_t before = read_config(), bad = before;
    strcpy(bad.watch[1].symbol, bad.watch[0].symbol); /* different name and kind */
    CHECK(dash_config_replace(&before, &bad) == ESP_ERR_INVALID_ARG);
    expect_config(before);
    bad = before;
    bad.brightness = 101;
    CHECK(dash_config_save(&bad) == ESP_ERR_INVALID_ARG);
    expect_config(before);
    bad = before;
    const uint16_t invalid_intervals[] = {0, 2, 4, 15, 31, UINT16_MAX};
    for (size_t i = 0; i < sizeof(invalid_intervals) / sizeof(invalid_intervals[0]); ++i) {
        bad.refresh_sec = invalid_intervals[i];
        CHECK(dash_config_save(&bad) == ESP_ERR_INVALID_ARG);
    }
    bad = before;
    bad.power_save = (power_save_mode_t)-1;
    CHECK(dash_config_save(&bad) == ESP_ERR_INVALID_ARG);
    bad.power_save = (power_save_mode_t)3;
    CHECK(dash_config_replace(&before, &bad) == ESP_ERR_INVALID_ARG);
    expect_config(before);
}

/* Literal provider assignments, including one zero price level and missing fields. */
static bool parse(const security_t *s, bool sina, time_t fetched, quote_t *out)
{
    char line[256];
    int size;
    if (sina) {
        size = snprintf(line, sizeof(line), "var hq_str_%s=\"sample,-,0,10.125,10.5,,,,"
                        "12,34,2,9.5,5,0,,,,,,,3,10.5,,,,,,,,,2026-12-02,10:00:00\";", s->symbol);
    } else {
        size = snprintf(line, sizeof(line), "v_%s=\"51~sample~%s~10.125~0~-~12~~~9.5~2~0~5"
                        "~~~~~~~10.5~3~~~~~~~~~~20261202100000~~~10.5~~~~34\";", s->symbol, s->symbol + 2);
    }
    CHECK(size > 0 && (size_t)size < sizeof(line));
    return market_quote_parse(line, sina, s, fetched, out);
}

static quote_t sample(const security_t *s, bool sina)
{
    quote_t q;
    CHECK(parse(s, sina, source_time + 10, &q));
    return q;
}

static quote_t read_quote(const security_t *s)
{
    quote_t q;
    CHECK(dash_quote_get(s->symbol, &q));
    CHECK(strcmp(s->symbol, q.symbol) == 0);
    return q;
}

static void expect_absent(const security_t *s)
{
    quote_t unused;
    if (dash_quote_get(s->symbol, &unused)) {
        fprintf(stderr, "Expected no quote for %s, read price %.3f\n", s->symbol, unused.price);
        exit(EXIT_FAILURE);
    }
}

static void provider_snapshots(bool sina, bool write)
{
    const security_t *assets[] = {&stock, &etf, &bond, &dash_indices[0]};
    for (size_t i = 0; i < sizeof(assets) / sizeof(assets[0]); ++i) {
        const security_t *s = assets[i];
        if (write) {
            expect_absent(s);
            quote_t q = sample(s, sina);
            dash_quote_put(&q);
        }
        quote_t got = read_quote(s);
        CHECK(strcmp(got.source, sina ? "新浪" : "腾讯") == 0);
        CHECK(got.asof == source_time && got.fetched == source_time + 10);
        CHECK(got.price == 10.125 && got.high == 10.5);
        CHECK(isnan(got.previous) && isnan(got.open) && isnan(got.low));
        if (s->kind == ASSET_BOND) CHECK(isnan(got.amount));
        else CHECK(got.amount == (sina ? 34 : 340000));
        if (s->kind == ASSET_STOCK || s->kind == ASSET_ETF) {
            CHECK(got.volume == (sina ? 12 : 1200));
            CHECK(got.bid[0] == 9.5 && got.bid_size[0] == (sina ? 2 : 200));
            CHECK(got.ask[0] == 10.5 && got.ask_size[0] == (sina ? 3 : 300));
        } else {
            CHECK(isnan(got.volume));
            CHECK(isnan(got.bid[0]) && isnan(got.bid_size[0]));
            CHECK(isnan(got.ask[0]) && isnan(got.ask_size[0]));
        }
        for (int level = 1; level < 5; ++level) {
            CHECK(isnan(got.bid[level]) && isnan(got.bid_size[level]));
            CHECK(isnan(got.ask[level]) && isnan(got.ask_size[level]));
        }
    }
    if (write) dash_quotes_checkpoint();
}

static void timestamp_boundary(void)
{
    for (int sina = 0; sina <= 1; ++sina) {
        quote_t q;
        CHECK(!parse(&stock, sina, source_time - 121, &q));
        CHECK(parse(&stock, sina, source_time - 120, &q));
        dash_quote_put(&q);
        CHECK(read_quote(&stock).asof == source_time);
    }
}

static void quote_order(void)
{
    quote_t original = sample(&stock, false), fallback = sample(&stock, true);
    uint64_t start = dash_quotes_generation();
    dash_quote_put(&original);
    CHECK(dash_quotes_generation() == start + 1);
    /* Later arrival, older source timestamp, different provider and price. */
    --fallback.asof;
    fallback.fetched += 60;
    fallback.price = 20;
    dash_quote_put(&fallback);
    quote_t got = read_quote(&stock);
    CHECK(got.asof == original.asof && got.fetched == original.fetched);
    CHECK(got.price == original.price && strcmp(got.source, original.source) == 0);
    ++fallback.asof;
    fallback.previous = 9; /* same-second correction */
    dash_quote_put(&fallback);
    got = read_quote(&stock);
    CHECK(got.asof == original.asof && got.previous == 9);
    CHECK(dash_quotes_generation() == start + 2);
    ++fallback.asof;
    fallback.price = 21;
    dash_quote_put(&fallback);
    got = read_quote(&stock);
    CHECK(got.asof == fallback.asof && got.price == 21 && strcmp(got.source, fallback.source) == 0);
    uint64_t version = dash_quotes_generation();
    dash_quote_put(&fallback); /* Exact repeat. */
    fallback.symbol[9] = 'x';
    fallback.source[sizeof(fallback.source) - 1] = 'x';
    dash_quote_put(&fallback); /* Bytes beyond the terminators carry no quote data. */
    dash_quote_put(&original); /* Older arrival. */
    quote_t untracked = sample(&held_stock, false);
    dash_quote_put(&untracked);
    dash_quotes_checkpoint();
    CHECK(dash_quotes_generation() == version);
}

static void generations(void)
{
    uint64_t all, prices;
    quote_t q = sample(&stock, false);
    dash_quote_generations(&all, &prices);
    CHECK(all == 0 && prices == 0);
    dash_quote_put(&q);
    dash_quote_put(&q);
    dash_quote_generations(&all, &prices);
    CHECK(all == 1 && prices == 1);
    ++q.fetched;
    dash_quote_put(&q);
    q.bid_size[0] = 12345;
    dash_quote_put(&q);
    dash_quote_generations(&all, &prices);
    CHECK(all == 3 && prices == 1);
    q.price += 1;
    dash_quote_put(&q);
    dash_quote_generations(&all, &prices);
    CHECK(all == 4 && prices == 2);
    dash_config_t cfg = read_config();
    cfg.count = 0;
    CHECK(dash_config_save(&cfg) == ESP_OK);
    dash_quote_generations(&all, &prices);
    CHECK(all == 5 && prices == 3 && dash_quotes_generation() == all);

    valuation_version_t version = {0};
    valuation_book_t book;
    dash_portfolio_t pf = positions();
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
    CHECK(dash_valuation_read(&version, true, &book));
    CHECK(book.count == pf.count && book.cash_cent == pf.cash_cent && !book.rows[0].price);
    q = sample(&pf.items[0].security, false);
    dash_quote_put(&q);
    CHECK(dash_valuation_read(&version, false, &book));
    CHECK(!strcmp(book.rows[0].symbol, q.symbol) && book.rows[0].price == q.price);
    CHECK(book.rows[0].asof == q.asof && book.rows[0].cost_milli == pf.items[0].cost_milli);
    ++q.fetched;
    q.ask_size[1] = 75;
    dash_quote_put(&q);
    CHECK(!dash_valuation_read(&version, false, &book));
    q.previous = 3;
    dash_quote_put(&q);
    CHECK(dash_valuation_read(&version, false, &book) && book.rows[0].previous == 3);
    ++q.asof;
    dash_quote_put(&q);
    CHECK(dash_valuation_read(&version, false, &book) && book.rows[0].asof == q.asof);
    pf.items[0].shares++;
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
    CHECK(dash_valuation_read(&version, false, &book) && book.rows[0].shares == pf.items[0].shares);
}

static void invalid_quote(void)
{
    quote_t q = sample(&stock, false);
    q.asof = 0;
    dash_quote_put(&q);
    expect_absent(&stock);
    q.asof = 1;
    dash_quote_put(&q);
    CHECK(read_quote(&stock).asof == 1);
    ++q.asof;
    const double bad[] = {NAN, INFINITY, 0.0, -1.0};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        q.price = bad[i];
        dash_quote_put(&q);
        quote_t got = read_quote(&stock);
        CHECK(got.price == 10.125 && got.asof == 1);
    }
    q.price = 11;
    memset(q.source, 'x', sizeof(q.source));
    dash_quote_put(&q);
    CHECK(read_quote(&stock).asof == 1 && dash_quotes_generation() == 1);
}

static void failed_save(bool commit, bool checkpoint)
{
    dash_config_t before = read_config(), bad = before;
    quote_t q = sample(&stock, false);
    dash_quote_put(&q);
    dash_quotes_checkpoint();
    bad.count = 0;
    bad.brightness = 18;
    bad.power_save = POWER_SAVE_OFF;
    if (commit) mock_fail_next_commit();
    else mock_fail_next_set();
    CHECK(dash_config_replace(&before, &bad) == ESP_FAIL);
    expect_config(before);
    CHECK(read_quote(&stock).price == q.price);
    if (checkpoint) {
        q = sample(&dash_indices[0], false);
        dash_quote_put(&q);
        dash_quotes_checkpoint();
        expect_config(before);
    }
}

static void prune(void)
{
    quote_t removed = sample(&bond, true), kept = sample(&stock, false);
    quote_t index = sample(&dash_indices[0], false);
    dash_quote_put(&removed);
    dash_quote_put(&kept);
    dash_quote_put(&index);
    dash_quotes_checkpoint();
    dash_config_t cfg = read_config();
    --cfg.count; /* remove the last watch item, the bond */
    CHECK(dash_config_save(&cfg) == ESP_OK);
    expect_absent(&bond);
    ++removed.asof; /* in-flight quote arrives after watchlist removal */
    dash_quote_put(&removed);
    expect_absent(&bond);
}

static void verify_pruned(void)
{
    dash_config_t expected = settings();
    ++expected.revision;
    --expected.count;
    expect_config(expected);
    expect_absent(&bond);
    CHECK(read_quote(&stock).price == 10.125);
    CHECK(read_quote(&dash_indices[0]).price == 10.125);
}

static void checkpoint_and_readd(void)
{
    verify_pruned();
    dash_quotes_checkpoint();
    dash_config_t cfg = settings();
    CHECK(dash_config_save(&cfg) == ESP_OK);
    expect_absent(&bond);
}

static void save_positions(void)
{
    dash_portfolio_t pf = positions();
    pf.revision = 987; /* The store owns this revision, independently of cfg_v1. */
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
    expect_portfolio(positions());
    expect_revisions(2, 2);
    quote_t q = sample(&held_stock, false);
    dash_quote_put(&q);
    dash_quotes_checkpoint();
}

static void verify_positions(void)
{
    expect_config(settings());
    expect_portfolio(positions());
    expect_revisions(2, 2);
    CHECK(read_quote(&held_stock).asof == source_time);
}

static dash_portfolio_t winning_positions(void)
{
    dash_portfolio_t pf = positions();
    ++pf.revision;
    pf.items[0].cost_milli = DASH_COST_MIN;
    pf.cash_cent = 0;
    pf.sort_mode = 1;
    pf.col_mode = 0;
    return pf;
}

static void portfolio_cas(void)
{
    dash_portfolio_t base = read_portfolio(), stale = base, winner = winning_positions();
    dash_config_t cfg = read_config();
    cfg.edge_page[EDGE_RIGHT] = PAGE_PORTFOLIO;
    CHECK(dash_config_save(&cfg) == ESP_OK);
    expect_revisions(3, 2);
    CHECK(dash_portfolio_replace(&base, &winner) == ESP_OK);
    stale.count = 0;
    CHECK(dash_portfolio_replace(&base, &stale) == ESP_ERR_INVALID_STATE);
    expect_revisions(3, 3);
    expect_portfolio(winner);
}

static void invalid_positions(void)
{
    dash_portfolio_t before = read_portfolio(), pf;
    uint64_t version = dash_quotes_generation();
    CHECK(dash_portfolio_save(NULL) == ESP_ERR_INVALID_ARG);
#define REJECT(change) do { \
    pf = before; change; \
    CHECK(dash_portfolio_replace(&before, &pf) == ESP_ERR_INVALID_ARG); \
} while (0)
    REJECT(pf.count = DASH_POS_MAX + 1);
    REJECT(pf.cash_cent = -1);
    REJECT(pf.cash_cent = DASH_CASH_MAX + 1);
    REJECT(pf.sort_mode = 4);
    REJECT(pf.col_mode = 3);
    REJECT(pf.items[0].shares = 0);
    REJECT(pf.items[0].shares = -1);
    REJECT(pf.items[0].shares = DASH_SHARES_MAX + 1);
    REJECT(pf.items[0].cost_milli = DASH_COST_MIN - 1);
    REJECT(pf.items[0].cost_milli = DASH_COST_MAX + 1);
    REJECT(pf.items[0].updated_at = -1);
    REJECT(pf.items[0].updated_at = (time_t)4102444801LL);
    REJECT(pf.items[0].security.kind = ASSET_INDEX);
    REJECT(pf.items[0].security.kind = (asset_kind_t)99);
    REJECT(strcpy(pf.items[0].security.symbol, "sh000300")); /* Index labelled as stock. */
    REJECT(strcpy(pf.items[1].security.symbol, "sz399006")); /* Index labelled as ETF. */
    REJECT(strcpy(pf.items[2].security.symbol, "sh000001")); /* Index labelled as bond. */
    REJECT(strcpy(pf.items[0].security.symbol, "sh60051x"));
    REJECT(strcpy(pf.items[0].security.symbol, "hk600519"));
    REJECT(memset(pf.items[0].security.symbol, '7', sizeof(pf.items[0].security.symbol)));
    REJECT(pf.items[0].security.name[0] = 0);
    REJECT(memset(pf.items[0].security.name, 'x', sizeof(pf.items[0].security.name)));
    REJECT(pf.items[1].security = pf.items[0].security);
#undef REJECT
    expect_portfolio(before);
    expect_revisions(2, 2);
    CHECK(dash_quotes_generation() == version);
    CHECK(read_quote(&held_stock).price == 10.125);
}

static void portfolio_failure(void (*fail)(void))
{
    dash_portfolio_t before = read_portfolio(), none = {0};
    uint64_t version = dash_quotes_generation();
    fail();
    CHECK(dash_portfolio_replace(&before, &none) == ESP_FAIL);
    CHECK(dash_quotes_generation() == version);
    verify_positions();
    quote_t q = sample(&dash_indices[0], true);
    dash_quote_put(&q);
    dash_quotes_checkpoint(); /* Must not commit a failed pos_v1 from a different handle. */
}

static void power_cut(bool after_write)
{
    dash_portfolio_t before = read_portfolio(), empty = {0};
    mock_cut_on_commit(after_write);
    dash_portfolio_replace(&before, &empty);
    CHECK(0); /* The simulated cut must kill this process inside nvs_commit. */
}

static void verify_empty_after_cut(void)
{
    expect_portfolio((dash_portfolio_t){.revision = 3});
    expect_config(settings());
    expect_revisions(2, 3);
    expect_absent(&held_stock); /* quotes_v1 on disk predates the committed removal. */
}

static void joint_tracking(void)
{
    const security_t *all[] = {&stock, &etf, &bond, &held_stock, &dash_indices[0]};
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); ++i) {
        quote_t q = sample(all[i], false);
        dash_quote_put(&q);
    }
    dash_quotes_checkpoint();
    uint64_t version = dash_quotes_generation();
    dash_portfolio_t pf = read_portfolio();
    --pf.count; /* Bond still on the watchlist. */
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
    CHECK(read_quote(&bond).price == 10.125 && dash_quotes_generation() == version);
    dash_config_t cfg = read_config();
    cfg.count = 1; /* ETF still held. Bond loses its final reference. */
    CHECK(dash_config_save(&cfg) == ESP_OK);
    CHECK(read_quote(&etf).asof == source_time && dash_quotes_generation() == version + 1);
    expect_absent(&bond);
    --pf.count; /* ETF now loses its final reference. */
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
    quote_t late = sample(&etf, true);
    dash_quote_put(&late);
    expect_absent(&etf);
    CHECK(dash_quotes_generation() == version + 2);
}

static void verify_joint(void)
{
    expect_revisions(3, 4);
    expect_absent(&etf);
    expect_absent(&bond);
    CHECK(read_quote(&stock).asof == source_time);
    CHECK(read_quote(&held_stock).asof == source_time);
    CHECK(read_quote(&dash_indices[0]).asof == source_time);
}

static void remove_then_readd(bool fail_checkpoint)
{
    dash_portfolio_t pf = read_portfolio(), empty = {0};
    CHECK(dash_portfolio_save(&empty) == ESP_OK);
    expect_absent(&held_stock);
    dash_config_t cfg = read_config();
    cfg.watch[cfg.count++] = held_stock; /* Re-add via the other tracking list. */
    if (fail_checkpoint) {
        mock_fail_next_commit();
        CHECK(dash_config_save(&cfg) == ESP_FAIL);
        expect_revisions(2, pf.revision + 1);
        expect_absent(&held_stock);
    }
    CHECK(dash_config_save(&cfg) == ESP_OK);
    expect_revisions(3, 3);
    expect_absent(&held_stock);
    /* Exit without an explicit quote checkpoint. */
}

static void full_union(bool write)
{
    dash_config_t cfg = settings();
    dash_portfolio_t pf = {0};
    cfg.count = DASH_WATCH_MAX;
    pf.count = DASH_POS_MAX;
    for (int i = 0; i < cfg.count; ++i) {
        cfg.watch[i] = stock;
        snprintf(cfg.watch[i].symbol, sizeof(stock.symbol), "sz%06d", i + 1);
    }
    for (int i = 0; i < pf.count; ++i) {
        pf.items[i] = (position_t){held_stock, 1, 1, 0};
        snprintf(pf.items[i].security.symbol, sizeof(stock.symbol), "sh%06d", 600000 + i);
    }
    if (write) {
        CHECK(dash_config_save(&cfg) == ESP_OK);
        CHECK(dash_portfolio_save(&pf) == ESP_OK);
    }
    for (int i = 0; i < 3 + cfg.count + pf.count; ++i) {
        const security_t *s = i < 3 ? &dash_indices[i] : i < 3 + cfg.count ? &cfg.watch[i - 3]
                                                       : &pf.items[i - 3 - cfg.count].security;
        if (write) {
            quote_t q = sample(s, false);
            q.price = i + 1;
            dash_quote_put(&q);
        }
        CHECK(read_quote(s).price == i + 1);
    }
    CHECK(cfg.count == 30 && pf.count == 30 && DASH_QUOTES_MAX == 63);
    cfg.revision = 3;
    pf.revision = 2;
    expect_config(cfg);
    expect_portfolio(pf);
    if (write) {
        CHECK(dash_quotes_generation() == 63);
        dash_quotes_checkpoint();
        cfg.count = pf.count = 31;
        CHECK(dash_config_save(&cfg) == ESP_ERR_INVALID_ARG);
        CHECK(dash_portfolio_save(&pf) == ESP_ERR_INVALID_ARG);
        cfg.count = pf.count = 41;
        CHECK(dash_config_save(&cfg) == ESP_ERR_INVALID_ARG);
        CHECK(dash_portfolio_save(&pf) == ESP_ERR_INVALID_ARG);
        expect_revisions(3, 2);
    }
}

static const char *active_key(const char *key)
{
    nvs_handle_t h;
    uint8_t mask = 0;
    CHECK(nvs_open("dashboard", NVS_READWRITE, &h) == ESP_OK);
    esp_err_t rc = nvs_get_u8(h, "banks", &mask);
    CHECK(rc == ESP_OK || rc == ESP_ERR_NVS_NOT_FOUND);
    nvs_close(h);
    if (!strcmp(key, "cfg_v1") && (mask & 1)) return "cfg_b";
    if (!strcmp(key, "pos_v1") && (mask & 2)) return "pos_b";
    if (!strcmp(key, "quotes_v1") && (mask & 4)) return "quotes_b";
    return key;
}

static void write_fixture(const char *key, const void *data, size_t len)
{
    nvs_handle_t h;
    CHECK(nvs_open("dashboard", NVS_READWRITE, &h) == ESP_OK);
    CHECK(nvs_set_blob(h, active_key(key), data, len) == ESP_OK && nvs_commit(h) == ESP_OK);
    nvs_close(h);
}

static size_t blob_size(const char *key)
{
    nvs_handle_t h;
    size_t len = 0;
    CHECK(nvs_open("dashboard", NVS_READWRITE, &h) == ESP_OK);
    CHECK(nvs_get_blob(h, active_key(key), NULL, &len) == ESP_OK);
    if (len == 4) {
        unsigned char header[4];
        CHECK(nvs_get_blob(h, active_key(key), header, &len) == ESP_OK);
        CHECK(header[0] == 'D' && header[1] == '2');
        len = header[2] + 256u * header[3];
    }
    nvs_close(h);
    return len;
}

static void legacy_fixtures(void)
{
    /* Frozen ESP32 cfg_v1 layout from before positions existed. The old enum was
     * CLOCK=0, MARKET=1, WATCH=2, SETTINGS=3, DETAIL=4. Only 0..2 were savable. */
    unsigned char cfg[1644] = {0};
    cfg[0] = 37;
    memcpy(cfg + 4, "sz000001", 9);
    memcpy(cfg + 14, "Bank", 5);
    memcpy(cfg + 84, "sh510300", 9);
    memcpy(cfg + 94, "ETF", 4);
    cfg[84 + 76] = 2; /* asset kind at offset 76 of each 80-byte security */
    cfg[1604] = 2; /* count */
    cfg[1608] = 2; /* RIGHT */
    cfg[1612] = 2; /* EDGE_PAGES */
    cfg[1616] = 2; cfg[1620] = 0; cfg[1624] = 1; cfg[1628] = 2;
    cfg[1632] = 30;
    cfg[1634] = 0x58; cfg[1635] = 0x02; /* sleep = 600, little endian */
    cfg[1636] = 91;
    cfg[1637] = cfg[1638] = cfg[1639] = 1;
    cfg[1640] = 2; /* SINA */
    write_fixture("cfg_v1", cfg, sizeof(cfg));

    unsigned char old[23][256] = {{0}};
    const char *symbols[] = {"sh000001", "sh600519", "sh510300", "sz000001"};
    const int slots[] = {0, 3, 5, 22};
    int64_t asof = 1796176800;
    double price = 10.125;
    for (int i = 0; i < 4; ++i) {
        unsigned char *row = old[slots[i]];
        memcpy(row, symbols[i], 9);
        memcpy(row + 10, "新浪", sizeof("新浪"));
        memcpy(row + 24, &asof, 8);
        memcpy(row + 40, &price, 8);
    }
    memset(old[5] + 10, 'x', 12); /* Invalid non-terminated source. */
    write_fixture("quotes_v1", old, sizeof(old));
}

static void verify_legacy(bool expanded)
{
    dash_config_t cfg = settings();
    cfg.revision = 37;
    cfg.count = 2;
    cfg.power_save = POWER_SAVE_AUTO;
    expect_config(cfg);
    expect_portfolio((dash_portfolio_t){.revision = 1});
    expect_revisions(37, 1);
    CHECK(blob_size("quotes_v1") == (expanded ? 1 + 2 * 256 : 23 * 256));
    uint64_t all, prices;
    dash_quote_generations(&all, &prices);
    /* On the migration boot, only the valid but untracked quote changes prices. */
    CHECK((all == 3 && prices == 1) || (all == 0 && prices == 0));
    CHECK(read_quote(&dash_indices[0]).asof == source_time);
    quote_t q = read_quote(&stock);
    CHECK(!strcmp(q.source, "新浪"));
    expect_absent(&held_stock);
    expect_absent(&etf);
}

static void deployed20(bool padded, bool misclassified_indices)
{
    dash_config_t cfg = read_config();
    dash_portfolio_t pf = read_portfolio();
    expect_revisions(375, 492);
    CHECK(cfg.count == 20 && pf.count == (misclassified_indices ? 18 : 20) && pf.cash_cent == 98765432123LL);
    CHECK(pf.privacy_mask && pf.sort_mode == (padded ? 0 : 3) && pf.col_mode == (padded ? 0 : 2));
    CHECK(cfg.edge == EDGE_RIGHT && dash_orientation_mode() == MODE_EDGE_PAGES);
    CHECK(cfg.edge_page[0] == PAGE_PORTFOLIO && cfg.edge_page[1] == PAGE_WATCH &&
          cfg.edge_page[2] == PAGE_CLOCK && cfg.edge_page[3] == PAGE_MARKET);
    CHECK(cfg.refresh_sec == 3 && cfg.sleep_sec == 600 && cfg.brightness == 77 && cfg.source_mode == SOURCE_SINA);
    CHECK(cfg.green_up && cfg.sort_by_change && cfg.dim_clock);
    CHECK(cfg.power_save == POWER_SAVE_AUTO && dash_power_save_mode() == POWER_SAVE_AUTO);
    int held = 0;
    for (int i = 0; i < 43; ++i) {
        const security_t *s;
        if (misclassified_indices && (i == 27 || i == 36)) {
            quote_t q;
            CHECK(!dash_quote_get(i == 27 ? "sh000852" : "sz399300", &q));
            continue;
        }
        if (i < 3) s = &dash_indices[i];
        else {
            char symbol[10], name[64];
            bool pos = i >= 23;
            snprintf(symbol, sizeof(symbol), "%s%06d", pos ? "sh" : "sz", pos ? 600020 + i : 1000 + i);
            snprintf(name, sizeof(name), "旧名%02d", i);
            memset(name + 8, 'A', 55);
            name[63] = 0;
            s = pos ? &pf.items[held].security : &cfg.watch[i - 3];
            CHECK(!strcmp(s->symbol, symbol) && !strcmp(s->name, name));
            const asset_kind_t kinds[] = {ASSET_STOCK, ASSET_ETF, ASSET_BOND};
            CHECK(s->kind == kinds[i % 3]);
            if (pos) {
                const position_t *p = &pf.items[held++];
                CHECK(p->shares == 100000000 - i && p->cost_milli == -999999990 + i);
                CHECK(p->updated_at == 4102444800LL - i);
            }
        }
        quote_t q = read_quote(s);
        CHECK(!strcmp(q.source, "legacy-feed") && q.asof == 1740000000 + i && q.fetched == q.asof + 7);
        for (int field = 0; field < 27; ++field) {
            double got;
            memcpy(&got, (const unsigned char *)&q + offsetof(quote_t, price) + 8 * field, 8);
            CHECK(got == 100 + i + field / 8.0);
        }
    }
}

static void wip_positions(unsigned char padding)
{
    /* Original WIP pos_v1 was 2112 bytes and ended at offset 2104 (privacy).
     * The next two bytes could contain either valid-looking modes or garbage. */
    unsigned char raw[2112] = {0};
    dash_portfolio_t pf = positions();
    raw[0] = 2;
    for (int i = 0; i < 3; ++i) {
        const position_t *p = &pf.items[i];
        unsigned char *row = raw + 8 + i * 104;
        memcpy(row, p->security.symbol, 9);
        memcpy(row + 10, p->security.name, strlen(p->security.name));
        row[76] = (unsigned char)p->security.kind;
        memcpy(row + 80, &p->shares, 8);
        memcpy(row + 88, &p->cost_milli, 8);
        memcpy(row + 96, &p->updated_at, 8);
    }
    raw[2088] = 3;
    memcpy(raw + 2096, &pf.cash_cent, 8);
    raw[2104] = 1;
    memset(raw + 2105, padding, sizeof(raw) - 2105);
    write_fixture("pos_v1", raw, sizeof(raw));
}

static void verify_wip(void)
{
    dash_portfolio_t pf = positions();
    pf.sort_mode = pf.col_mode = 0;
    expect_portfolio(pf);
    pf.sort_mode = 2;
    pf.col_mode = 1;
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
    CHECK(blob_size("pos_v1") == offsetof(dash_portfolio_t, col_mode) + 1);
}

static void checkpoint_failure(bool retry)
{
    quote_t q = read_quote(&held_stock);
    ++q.asof;
    q.price = 15;
    dash_quote_put(&q);
    uint64_t version = dash_quotes_generation();
    if (retry) mock_fail_next_commit(); else mock_fail_next_set();
    dash_quotes_checkpoint();
    CHECK(read_quote(&held_stock).price == 15 && dash_quotes_generation() == version);
    if (retry) dash_quotes_checkpoint(); /* No put between the failed and successful saves. */
}

int main(int argc, char **argv)
{
    CHECK(argc == 2 || (argc == 4 && (!strcmp(argv[1], "refresh") || !strcmp(argv[1], "power-save"))));
    const char *step = argv[1];
    if (!strcmp(step, "boot-read-error")) {
        mock_fail_next_get(active_key("pos_v1"));
        CHECK(dash_store_init() == ESP_FAIL);
        return EXIT_SUCCESS;
    }
    if (!strcmp(step, "migration-fails") || !strcmp(step, "add-after-boot-prune-fails")) mock_fail_next_commit();
    CHECK(dash_store_init() == ESP_OK);
    if (argc == 4) {
        int previous = atoi(argv[2]), next = atoi(argv[3]);
        if (!strcmp(step, "refresh")) change_refresh(previous, next);
        else change_power_save((power_save_mode_t)previous, (power_save_mode_t)next);
    } else if (strcmp(step, "seed") == 0) seed();
    else if (strcmp(step, "cas") == 0) cas();
    else if (strcmp(step, "verify-cas") == 0) verify_cas();
    else if (strcmp(step, "invalid-config") == 0) invalid_config();
    else if (strcmp(step, "verify-config") == 0) expect_config(settings());
    else if (strcmp(step, "set-fails") == 0) failed_save(false, false);
    else if (strcmp(step, "commit-fails") == 0) failed_save(true, false);
    else if (strcmp(step, "commit-fails-then-checkpoint") == 0) failed_save(true, true);
    else if (strcmp(step, "verify-rollback") == 0) {
        expect_config(settings());
        CHECK(read_quote(&stock).price == 10.125);
    } else if (strcmp(step, "verify-checkpoint-rollback") == 0) {
        CHECK(read_quote(&dash_indices[0]).price == 10.125);
        expect_config(settings());
    } else if (strcmp(step, "save-tencent") == 0) provider_snapshots(false, true);
    else if (strcmp(step, "restore-tencent") == 0) provider_snapshots(false, false);
    else if (strcmp(step, "save-sina") == 0) provider_snapshots(true, true);
    else if (strcmp(step, "restore-sina") == 0) provider_snapshots(true, false);
    else if (strcmp(step, "timestamp-boundary") == 0) timestamp_boundary();
    else if (strcmp(step, "quote-order") == 0) quote_order();
    else if (!strcmp(step, "generations")) generations();
    else if (strcmp(step, "invalid-quote") == 0) invalid_quote();
    else if (strcmp(step, "prune") == 0) prune();
    else if (strcmp(step, "verify-pruned") == 0) verify_pruned();
    else if (strcmp(step, "checkpoint-and-readd") == 0) checkpoint_and_readd();
    else if (strcmp(step, "prune-checkpoint-readd") == 0) {
        prune();
        checkpoint_and_readd();
    } else if (strcmp(step, "verify-readded") == 0) {
        CHECK(read_config().count == settings().count);
        expect_absent(&bond);
    } else if (!strcmp(step, "add-after-boot-prune-fails")) {
        dash_config_t cfg = read_config();
        CHECK(cfg.count == 2 && read_quote(&stock).asof == source_time);
        dash_portfolio_t pf = positions();
        CHECK(dash_portfolio_save(&pf) == ESP_OK);
        expect_absent(&bond); /* Last boot's cleanup failed; the position add retries it. */
    } else if (!strcmp(step, "verify-added-after-prune")) {
        expect_revisions(3, 2);
        expect_portfolio(positions());
        expect_absent(&bond);
    } else if (!strcmp(step, "positions")) save_positions();
    else if (!strcmp(step, "verify-positions")) verify_positions();
    else if (!strcmp(step, "portfolio-cas")) portfolio_cas();
    else if (!strcmp(step, "verify-portfolio-cas")) {
        expect_portfolio(winning_positions());
        expect_revisions(3, 3);
        dash_config_t cfg = read_config();
        CHECK(cfg.edge_page[EDGE_RIGHT] == PAGE_PORTFOLIO);
    } else if (!strcmp(step, "invalid-positions")) invalid_positions();
    else if (!strcmp(step, "manual-positions")) {
        dash_portfolio_t pf = positions();
        strcpy(pf.items[0].security.symbol, "sh605123");
        strcpy(pf.items[1].security.symbol, "sz158001"); /* New ranges need no lookup-table update. */
        strcpy(pf.items[2].security.symbol, "sz129001");
        CHECK(dash_portfolio_save(&pf) == ESP_OK);
        expect_portfolio(pf);
    } else if (!strcmp(step, "pf-open-fails")) portfolio_failure(mock_fail_next_open);
    else if (!strcmp(step, "pf-set-fails")) portfolio_failure(mock_fail_next_set);
    else if (!strcmp(step, "pf-commit-fails")) portfolio_failure(mock_fail_next_commit);
    else if (!strcmp(step, "selector-fails") || !strcmp(step, "selector-remove-fails")) {
        bool durable = !strcmp(step, "selector-remove-fails");
        dash_portfolio_t old = read_portfolio(), empty = {0};
        mock_fail_selector(durable);
        CHECK(dash_portfolio_replace(&old, &empty) == (durable ? ESP_ERR_NVS_REMOVE_FAILED : ESP_FAIL));
        expect_portfolio(old);
        dash_config_t cfg = read_config();
        CHECK(dash_config_save(&cfg) == (durable ? ESP_ERR_NVS_REMOVE_FAILED : ESP_OK));
    } else if (!strcmp(step, "verify-selector-rollback")) {
        expect_revisions(3, 2);
        expect_portfolio(positions());
    } else if (!strcmp(step, "cut-before-commit")) power_cut(false);
    else if (!strcmp(step, "cut-after-commit")) power_cut(true);
    else if (!strcmp(step, "verify-empty-after-cut")) verify_empty_after_cut();
    else if (!strcmp(step, "joint-tracking")) joint_tracking();
    else if (!strcmp(step, "verify-joint")) verify_joint();
    else if (!strcmp(step, "readd")) remove_then_readd(false);
    else if (!strcmp(step, "readd-fails-retry")) remove_then_readd(true);
    else if (!strcmp(step, "verify-readd-no-quote")) {
        expect_revisions(3, 3);
        dash_config_t cfg = read_config();
        CHECK(cfg.count == 4 && !strcmp(cfg.watch[3].symbol, held_stock.symbol));
        expect_absent(&held_stock);
    } else if (!strcmp(step, "full-union")) full_union(true);
    else if (!strcmp(step, "verify-full-union")) full_union(false);
    else if (!strcmp(step, "legacy-fixtures")) legacy_fixtures();
    else if (!strcmp(step, "verify-legacy")) verify_legacy(true);
    else if (!strcmp(step, "legacy20-modes")) deployed20(false, false);
    else if (!strcmp(step, "legacy20-padding")) deployed20(true, false);
    else if (!strcmp(step, "legacy20-indices-modes")) deployed20(false, true);
    else if (!strcmp(step, "legacy20-indices-padding")) deployed20(true, true);
    else if (!strcmp(step, "migration-fails")) verify_legacy(false);
    else if (!strcmp(step, "wip-padding")) wip_positions(0xa5);
    else if (!strcmp(step, "wip-plausible-padding")) wip_positions(1);
    else if (!strcmp(step, "verify-wip")) verify_wip();
    else if (!strcmp(step, "verify-upgraded-positions")) {
        dash_portfolio_t pf = positions();
        pf.sort_mode = 2; pf.col_mode = 1; ++pf.revision;
        expect_portfolio(pf);
    } else if (!strcmp(step, "short-quotes")) {
        quote_t corrupt[22] = {0};
        corrupt[0] = sample(&stock, true);
        write_fixture("quotes_v1", corrupt, sizeof(corrupt));
    } else if (!strcmp(step, "verify-short-quotes")) {
        expect_absent(&stock);
        expect_config(settings());
    } else if (!strcmp(step, "bad-pos-flag") || !strcmp(step, "bad-pos-index") || !strcmp(step, "short-pos")) {
        dash_portfolio_t pf = positions();
        size_t len = blob_size("pos_v1");
        if (!strcmp(step, "bad-pos-flag")) memset(&pf.privacy_mask, 0xff, sizeof(pf.privacy_mask));
        else if (!strcmp(step, "bad-pos-index")) strcpy(pf.items[0].security.symbol, "sz399300");
        else --len;
        write_fixture("pos_v1", &pf, len);
    } else if (!strcmp(step, "verify-bad-pos")) {
        expect_portfolio((dash_portfolio_t){.revision = 1});
        expect_absent(&held_stock);
        expect_config(settings());
    } else if (!strcmp(step, "checkpoint-set-fails")) checkpoint_failure(false);
    else if (!strcmp(step, "checkpoint-retry")) checkpoint_failure(true);
    else if (!strcmp(step, "verify-retried-quote")) CHECK(read_quote(&held_stock).price == 15);
    else {
        fprintf(stderr, "Unknown test step %s\n", step);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
