/* One-minute quote replays through the production store, UI timer and LVGL software renderer.
 * Host elapsed time includes simulated timer dispatch and RGB565 drawing, with no physical SPI wait. */
enum { DEPTH_TICKS = 60 };
typedef enum { TIMESTAMP_ONLY, ONE_BID_SIZE, ALL_LEVELS } depth_workload_t;

static int compare_elapsed(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double replay_levels(quote_t *q, depth_workload_t mode, const char *frames) {
    static const char *const names[] = {"timestamp only", "one bid quantity", "all ten prices and quantities"};
    double duration[DEPTH_TICKS];
    uint64_t begin_pixels = flushed_pixels, begin_book = measured_pixels;
    unsigned before_reads = quote_reads;
    for (int t = 0; t < DEPTH_TICKS; ++t) {
        q->fetched = q->asof = ++host_now;
        if (mode == ONE_BID_SIZE) q->bid_size[2] = t % 2 ? 1700 : 800;
        if (mode == ALL_LEVELS) {
            q->price = q->previous + (t % 3 - 1) * 0.01;
            for (int level = 0; level < 5; ++level) {
                q->ask[level] = q->price + (level + 1) * 0.01;
                q->bid[level] = q->price - (level + 1) * 0.01;
                q->ask_size[level] = 100 * (2 + (7 * t + 3 * level) % 47);
                q->bid_size[level] = 100 * (4 + (11 * t + 5 * level) % 43);
            }
        }
        uint64_t prior_pixels = flushed_pixels;
        double start = host_monotonic_ms();
        dash_quote_put(q);
        pump(1000);
        duration[t] = host_monotonic_ms() - start;
        /* A busy book must not consume LVGL's damage list and fall back to a full frame. */
        CHECK(flushed_pixels - prior_pixels < D_SCREEN_SIZE * D_SCREEN_SIZE);
        if (frames && t < 8) {
            char name[24]; snprintf(name, sizeof(name), "depth-replay-%02d", t);
            snapshot(frames, name);
        }
    }
    uint64_t book = measured_pixels - begin_book, total = flushed_pixels - begin_pixels;
    double percent = 100.0 * total / (D_SCREEN_SIZE * D_SCREEN_SIZE * DEPTH_TICKS);
    qsort(duration, DEPTH_TICKS, sizeof(duration[0]), compare_elapsed);
    printf("DEPTH %s: %d ticks, %.0f book pixels/tick, %.2f%% of screen/tick total, "
           "host median %.3f ms, p95 %.3f ms, %u quote reads\n", names[mode], DEPTH_TICKS,
           (double)book / DEPTH_TICKS, percent, duration[DEPTH_TICKS / 2], duration[DEPTH_TICKS * 95 / 100 - 1],
           quote_reads - before_reads);
    if (mode == TIMESTAMP_ONLY) CHECK(book == 0);
    else CHECK(book > 0);
    if (mode != ALL_LEVELS) CHECK(quote_reads - before_reads == DEPTH_TICKS);
    return (double)book / DEPTH_TICKS;
}

static void depth_replay(const char *frames) {
    host_use_panel_strips();
    cfg.sleep_sec = 0;
    save_five();
    dash_portfolio_t pf;
    dash_portfolio_get(&pf);
    for (int i = pf.count; i < DASH_POS_MAX; ++i) {
        position_t *p = &pf.items[i];
        snprintf(p->security.symbol, sizeof(p->security.symbol), "sz%06d", 2200 + i);
        strcpy(p->security.name, "回放样本");
        p->security.kind = ASSET_STOCK;
        p->shares = 100; p->cost_milli = 105000;
    }
    pf.count = DASH_POS_MAX;
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
    all_quotes(host_now);
    for (int i = 5; i < pf.count; ++i) {
        quote_t other = {.price = 10.5, .previous = 10.4, .asof = host_now, .fetched = host_now};
        strcpy(other.symbol, pf.items[i].security.symbol);
        dash_quote_put(&other);
    }
    chart_samples();
    quote_t q = detail_stock_quote();
    q.fetched = q.asof = host_now;
    dash_quote_put(&q);
    start_portfolio(); tap_action("贵州茅台"); tap_action("日K");
    lv_obj_t *body = detail_body();
    detail_footer(&q, candles[0].fetched, expect_text(body, "买5"));
    lv_obj_t *book = lv_obj_get_parent(expect_text(body, "买盘"));
    unsigned children = lv_obj_get_child_count(book);
    lv_area_t depth = bounds(book), viewport = bounds(body);
    CHECK(depth.y1 >= viewport.y1 && depth.y2 <= viewport.y2);
    /* Exclude neighboring separators, which share physical pixel-pair alignment. */
    depth.y1 += 2; depth.y2 -= 2;
    host_measure_region(depth);
    pump(1500);
    unsigned idle_flushes = flushes, idle_reads = quote_reads;
    pump(3000);
    CHECK(flushes == idle_flushes && quote_reads == idle_reads);
    replay_levels(&q, TIMESTAMP_ONLY, NULL);
    double one = replay_levels(&q, ONE_BID_SIZE, NULL);
    double all = replay_levels(&q, ALL_LEVELS, frames);
    CHECK(one < all && lv_obj_get_child_count(book) == children);
    CHECK(lv_obj_get_parent(expect_text(body, "买盘")) == book && active_period == PERIOD_DAY);
    puts("PASS retained order book at 1 Hz with full portfolio, zero idle flushes and localized depth redraws");
}
