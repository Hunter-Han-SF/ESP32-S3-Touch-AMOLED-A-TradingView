#include "dashboard.h"
#include "market_parse.h"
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
        .green_up = true, .sort_by_change = true, .dim_clock = true,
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
    for (int i = 0; i < 4; ++i) CHECK(got.edge_page[i] == expected.edge_page[i]);
    CHECK(got.refresh_sec == expected.refresh_sec && got.sleep_sec == expected.sleep_sec);
    CHECK(got.brightness == expected.brightness && got.source_mode == expected.source_mode);
    CHECK(got.green_up == expected.green_up && got.sort_by_change == expected.sort_by_change);
    CHECK(got.dim_clock == expected.dim_clock);
}

static void seed(void)
{
    CHECK(read_config().refresh_sec == 5);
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
    expect_config(cfg);
}

static void change_refresh(int previous, int next)
{
    nvs_handle_t nvs;
    dash_config_t cfg;
    size_t size = sizeof(cfg);
    CHECK(nvs_open("dashboard", NVS_READWRITE, &nvs) == ESP_OK);
    CHECK(nvs_get_blob(nvs, "cfg_v1", &cfg, &size) == ESP_OK && size == sizeof(cfg));
    nvs_close(nvs);
    CHECK(cfg.refresh_sec == previous);
    expect_config(cfg);
    cfg.refresh_sec = next;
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
    dash_quote_put(&original);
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
    ++fallback.asof;
    fallback.price = 21;
    dash_quote_put(&fallback);
    got = read_quote(&stock);
    CHECK(got.asof == fallback.asof && got.price == 21 && strcmp(got.source, fallback.source) == 0);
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
}

static void failed_save(bool commit, bool checkpoint)
{
    dash_config_t before = read_config(), bad = before;
    quote_t q = sample(&stock, false);
    dash_quote_put(&q);
    dash_quotes_checkpoint();
    bad.count = 0;
    bad.brightness = 18;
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

int main(int argc, char **argv)
{
    CHECK(argc == 2 || (argc == 4 && strcmp(argv[1], "refresh") == 0));
    CHECK(dash_store_init() == ESP_OK);
    const char *step = argv[1];
    if (argc == 4) change_refresh(atoi(argv[2]), atoi(argv[3]));
    else if (strcmp(step, "seed") == 0) seed();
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
    } else {
        fprintf(stderr, "Unknown test step %s\n", step);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
