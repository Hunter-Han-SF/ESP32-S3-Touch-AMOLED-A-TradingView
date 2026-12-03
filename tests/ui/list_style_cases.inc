LV_FONT_DECLARE(dash_watch_title_font);

/* Observed quote replay. Verify every plotted vertex against its source time and price. */
static const int sample_seconds[] = {0, 20, 50, 65, 90, 130, 150, 210};
static const struct {
    security_t security;
    const char *code;
    double previous, prices[8];
} watch_replay[] = {
    {{"sh600519", "贵州茅台", ASSET_STOCK}, "SH.600519", 1465.50, {1472.80, 1476.90, 1474.20, 1477.70, 1475.50, 1480.20, 1478.80, 1481.06}},
    {{"sh510300", "沪深300ETF华泰柏瑞", ASSET_ETF}, "SH.510300", 4.183, {4.165, 4.171, 4.167, 4.169, 4.162, 4.165, 4.155, 4.159}},
    {{"sz000001", "平安银行", ASSET_STOCK}, "SZ.000001", 12.22, {12.21, 12.18, 12.20, 12.17, 12.19, 12.14, 12.17, 12.16}},
    {{"sh000001", "上证指数", ASSET_INDEX}, "SH.000001", 3674.49, {3644.20, 3654.60, 3649.18, 3660.24, 3652.10, 3658.18, 3646.10, 3653.22}},
    {{"sh113050", "南银转债", ASSET_BOND}, "SH.113050", 117.860, {117.970, 118.200, 118.140, 118.330, 118.210, 118.400, 118.390, 118.520}},
};
#define WATCH_QUOTED ((int)(sizeof(watch_replay) / sizeof(watch_replay[0])))
static const security_t watch_missing = {"sz300750", "宁德时代", ASSET_STOCK};

static void publish_watch(const char *symbol, time_t asof, double price, double previous) {
    quote_t q = {.source = "腾讯", .asof = asof, .fetched = asof, .price = price, .previous = previous};
    strcpy(q.symbol, symbol);
    dash_quote_put(&q);
}

static void replay_watch(int i, time_t asof, double price, double previous) {
    publish_watch(watch_replay[i].security.symbol, asof, price, previous);
}

static lv_obj_t *watch_row(int i) {
    lv_obj_t *row = action_of(find_label(screen, i == WATCH_QUOTED ? "SZ.300750" : watch_replay[i].code));
    CHECK(row);
    return row;
}

static void check_black_row(lv_obj_t *row, bool divider) {
    lv_area_t r = bounds(row);
    CHECK(lv_color_eq(lv_obj_get_style_bg_color(row, 0), lv_color_black()) && !lv_obj_get_style_radius(row, 0));
    int x = r.x1 + 18;
    CHECK(frame[r.y1 + 2][x] == 0);
    CHECK(frame[r.y1][x] == (divider ? lv_color_to_u16(lv_color_hex(D_RULE)) : 0));
    CHECK(frame[r.y1 + 1][x] == 0 && frame[r.y1 - 1][x] == 0);
}

static unsigned actionable_children(lv_obj_t *root) {
    if (lv_obj_has_flag(root, LV_OBJ_FLAG_HIDDEN)) return 0;
    unsigned count = lv_obj_has_flag(root, LV_OBJ_FLAG_CLICKABLE) && lv_obj_get_user_data(root);
    for (unsigned i = 0; i < lv_obj_get_child_count(root); ++i) count += actionable_children(lv_obj_get_child(root, i));
    return count;
}

static void check_watch_order(const int order[WATCH_QUOTED + 1]) {
    int y = bounds(watch_row(order[0])).y1;
    for (int i = 0; i <= WATCH_QUOTED; ++i) CHECK(bounds(watch_row(order[i])).y1 == y + i * 64);
}

static void check_replayed_line(int i, bool check_pixels) {
    lv_obj_t *line = find_class(watch_row(i), &lv_line_class);
    CHECK(line && lv_line_get_point_count(line) == 8);
    const lv_point_precise_t *p = lv_line_get_points(line);
    const double *prices = watch_replay[i].prices;
    double lo = prices[0], hi = prices[0];
    for (int k = 1; k < 8; ++k) { lo = fmin(lo, prices[k]); hi = fmax(hi, prices[k]); }
    for (int k = 0; k < 8; ++k) {
        CHECK(p[k].x == 1 + 81 * sample_seconds[k] / sample_seconds[7]);
        CHECK(p[k].y == 25 - (int)lround(22 * (prices[k] - lo) / (hi - lo)));
    }
    unsigned color = (prices[7] > watch_replay[i].previous) == cfg.green_up ? D_GREEN : D_RED;
    CHECK(lv_color_eq(lv_obj_get_style_line_color(line, 0), lv_color_hex(color)));
    if (check_pixels) {
        lv_area_t r = bounds(line);
        int painted = 0;
        for (int y = r.y1; y <= r.y2; ++y)
            for (int x = r.x1; x <= r.x2; ++x) painted += frame[y][x] == lv_color_to_u16(lv_color_hex(color));
        CHECK(painted > 25);
    }
}

static void watchlist_cases(const char *frames) {
    dash_config_get(&cfg);
    cfg.count = 0; cfg.mode = MODE_FIXED; cfg.edge = EDGE_TOP; cfg.green_up = false; cfg.sort_by_change = false;
    CHECK(dash_config_save(&cfg) == ESP_OK); pump(800);
    tap_action("自选"); pump(2400);
    lv_obj_t *add = find_action(screen, "用手机添加证券");
    CHECK(page == PAGE_WATCH && any("还没有自选") && add && actionable_children(scroll_body(add)) == 1);
    CHECK(lv_color_eq(lv_obj_get_style_bg_color(add, 0), lv_color_hex(D_FG)));
    CHECK(!any("手机管理") && !any("手动顺序") && !any("涨幅"));
    if (frames) snapshot(frames, "watchlist-empty");
    tap_action("用手机添加证券");
    CHECK(any("0042") && any("http://") && find_class(screen, &lv_qrcode_class));
    tap_action("返回看板"); CHECK(page == PAGE_WATCH && any("还没有自选"));

    const time_t start = host_now - sample_seconds[7];
    cfg.count = WATCH_QUOTED + 1;
    for (int i = 0; i < WATCH_QUOTED; ++i) cfg.watch[i] = watch_replay[i].security;
    cfg.watch[WATCH_QUOTED] = watch_missing;
    CHECK(dash_config_save(&cfg) == ESP_OK);
    for (int i = 0; i < WATCH_QUOTED; ++i) replay_watch(i, start, watch_replay[i].prices[0], watch_replay[i].previous);
    pump(800);
    CHECK(!any("用手机添加证券") && !any("手机管理") && !active_symbol[0] && !active_sectors);
    lv_obj_t *sort = find_action(screen, "手动顺序"), *body = scroll_body(sort);
    lv_area_t chip = bounds(sort), title = bounds(expect_text(body, "自选"));
    CHECK(chip.x2 == bounds(body).x2 && lv_area_get_width(&chip) < 120 && title.x1 == bounds(body).x1);
    CHECK(title.y1 >= chip.y1 && title.y1 <= chip.y2 && title.y2 < bounds(watch_row(0)).y1);
    CHECK(lv_obj_get_style_text_font(expect_text(body, "自选"), 0) == &dash_watch_title_font);
    const uint32_t title_chars[] = {0x81ea, 0x9009}; /* 自选 */
    for (int k = 0; k < 2; ++k) {
        lv_font_glyph_dsc_t glyph, normal;
        CHECK(lv_font_get_glyph_dsc(&dash_watch_title_font, &glyph, title_chars[k], 0) && !glyph.is_placeholder);
        CHECK(lv_font_get_glyph_dsc(&dash_font, &normal, title_chars[k], 0));
        CHECK(glyph.box_h > normal.box_h && glyph.box_w > normal.box_w);
    }
    for (int i = 0; i <= WATCH_QUOTED; ++i) CHECK(!find_class(watch_row(i), &lv_line_class));
    int full_name_width = lv_obj_get_width(find_label(watch_row(0), "贵州茅台"));
    CHECK(find_label(watch_row(WATCH_QUOTED), "暂无报价") && find_label(watch_row(WATCH_QUOTED), "--"));
    unsigned chart_calls = chart_reads, requests = refreshes;
    quote_t duplicate;
    CHECK(dash_quote_get(watch_replay[0].security.symbol, &duplicate));
    duplicate.fetched += 5; dash_quote_put(&duplicate); pump(800);
    CHECK(!find_class(watch_row(0), &lv_line_class));
    for (int k = 1; k < 8; ++k) {
        for (int i = 0; i < WATCH_QUOTED; ++i)
            replay_watch(i, start + sample_seconds[k], watch_replay[i].prices[k], watch_replay[i].previous);
        pump(800);
    }
    for (int i = 0; i < WATCH_QUOTED; ++i) check_replayed_line(i, i < 4);
    for (int i = 0; i < 4; ++i) check_black_row(watch_row(i), i != 0);
    lv_obj_t *etf = watch_row(1), *px = expect_text(etf, "4.159"), *pct = expect_text(etf, "-0.57%");
    lv_area_t top = bounds(px), bottom = bounds(pct), spark = bounds(find_class(etf, &lv_line_class));
    CHECK(bounds(find_label(etf, "SH.510300")).x2 < spark.x1 && spark.x2 < top.x1);
    CHECK(top.x2 == bottom.x2 && top.y2 < bottom.y1 && top.x2 == bounds(body).x2);
    CHECK(lv_color_eq(lv_obj_get_style_text_color(px, 0), lv_color_hex(D_GREEN)));
    CHECK(lv_obj_get_width(find_label(watch_row(0), "贵州茅台")) < full_name_width);
    if (frames) snapshot(frames, "watchlist");
    unsigned reads = quote_reads, paints = flushes; pump(2400);
    CHECK(quote_reads == reads && flushes == paints);

    const int descending[] = {0, 4, 2, 1, 3, 5}, ascending[] = {3, 1, 2, 4, 0, 5};
    dash_config_get(&cfg);
    uint32_t revision = cfg.revision;
    tap_action("手动顺序"); check_watch_order(descending);
    tap_action("涨幅 ↓"); check_watch_order(ascending);
    tap_action("涨幅 ↑");
    const int manual[] = {0, 1, 2, 3, 4, 5};
    CHECK(find_action(screen, "手动顺序")); check_watch_order(manual);
    tap_action("手动顺序"); tap_action("涨幅 ↓");
    for (int i = 0; i < WATCH_QUOTED; ++i) check_replayed_line(i, false);
    dash_config_get(&cfg);
    CHECK(chart_reads == chart_calls && refreshes == requests && !cfg.sort_by_change && cfg.revision == revision);
    tap_action("上证指数"); CHECK(page == PAGE_DETAIL && !strcmp(active_symbol, "sh000001"));
    key(INPUT_BACK); CHECK(page == PAGE_WATCH && find_action(screen, "涨幅 ↑"));
    check_watch_order(ascending);

    security_t swap = cfg.watch[2]; cfg.watch[2] = cfg.watch[3]; cfg.watch[3] = swap;
    cfg.green_up = true; cfg.sort_by_change = true;
    CHECK(dash_config_save(&cfg) == ESP_OK); pump(800);
    CHECK(find_action(screen, "涨幅 ↓")); check_watch_order(descending);
    for (int i = 0; i < WATCH_QUOTED; ++i) check_replayed_line(i, false);
    /* Equal changes follow the reordered phone list. Both undefined changes stay last. */
    replay_watch(2, host_now + 10, 11, 10); replay_watch(3, host_now + 10, 3300, 3000);
    replay_watch(1, host_now + 10, 4.159, NAN); pump(800);
    const int tied_desc[] = {3, 2, 0, 4, 1, 5}, tied_asc[] = {4, 0, 3, 2, 1, 5};
    check_watch_order(tied_desc); tap_action("涨幅 ↓"); check_watch_order(tied_asc);

    /* Same-second corrections replace the last point. An older retrieval cannot add one. */
    lv_obj_t *line = find_class(watch_row(3), &lv_line_class);
    CHECK(line && lv_line_get_point_count(line) == 9);
    int old_y = lv_line_get_points(line)[8].y;
    replay_watch(3, host_now + 10, 3800, 3000); pump(800);
    line = find_class(watch_row(3), &lv_line_class);
    CHECK(lv_line_get_point_count(line) == 9 && lv_line_get_points(line)[8].y < old_y);
    replay_watch(3, host_now + 9, 3200, 3000); pump(800);
    CHECK(lv_line_get_point_count(line) == 9 && find_label(watch_row(3), "3800.00"));

    /* These two source times are on the same UTC date, across Beijing midnight. */
    time_t midnight = ((host_now + 8 * 3600) / 86400 + 1) * 86400 - 8 * 3600;
    replay_watch(3, midnight - 5, 3801, 3000); pump(800);
    CHECK(find_class(watch_row(3), &lv_line_class));
    host_now = midnight + 5;
    replay_watch(3, host_now, 3800, 3800); pump(800);
    CHECK(!find_class(watch_row(3), &lv_line_class) && find_label(watch_row(2), "12-02"));
    replay_watch(3, host_now + 10, 3800, 3800); pump(800);
    line = find_class(watch_row(3), &lv_line_class);
    CHECK(line && lv_line_get_point_count(line) == 2 && lv_line_get_points(line)[0].y == lv_line_get_points(line)[1].y);
    CHECK(lv_color_eq(lv_obj_get_style_line_color(line, 0), lv_color_hex(D_MUTED)));

    /* A row hides its index line for a single-quote stock. When the index sorts back,
     * its point array address is unchanged but the line must pick up its new length. */
    cfg.count = 2; cfg.watch[0] = watch_replay[3].security; cfg.watch[1] = watch_missing;
    cfg.sort_by_change = false; CHECK(dash_config_save(&cfg) == ESP_OK); pump(800);
    tap_action("手动顺序");
    lv_obj_t *first_slot = watch_row(3);
    publish_watch(watch_missing.symbol, host_now + 12, 110, 100); pump(800);
    CHECK(watch_row(WATCH_QUOTED) == first_slot && !find_class(first_slot, &lv_line_class));
    for (int k = 0; k < 24; ++k) { replay_watch(3, host_now + 20 + k, 3800 + k, 3800); pump(800); }
    CHECK(lv_line_get_point_count(find_class(watch_row(3), &lv_line_class)) == 20);
    publish_watch(watch_missing.symbol, host_now + 12, 90, 100); pump(800);
    CHECK(watch_row(3) == first_slot);
    line = find_class(first_slot, &lv_line_class);
    CHECK(line && lv_line_get_point_count(line) == 20);
    for (int k = 0; k < 20; ++k) {
        const lv_point_precise_t p = lv_line_get_points(line)[k];
        CHECK(p.x == 1 + 81 * k / 19 && p.y == 25 - (int)lround(22.0 * k / 19));
    }
    puts("PASS watchlist black rows, stacked prices, empty pairing and return, replayed source-time strokes, both sort directions, ties, symbols, corrections, Beijing midnight, 20-point window, reused rows and idle rendering");
}

/* Persist only one close for each quoted symbol. The reload process must obtain the
 * earlier vertices from the market minute feed, including when the latest quote is missing. */
static void save_watch_close(void) {
    tap_action("自选排序"); tap_action("涨幅降序");
    dash_config_get(&cfg);
    CHECK(cfg.sort_by_change);
    cfg.count = DASH_WATCH_MAX;
    for (int i = 0; i < cfg.count; ++i) {
        security_t *s = &cfg.watch[i];
        snprintf(s->symbol, sizeof(s->symbol), "sz%06d", 100 + i);
        snprintf(s->name, sizeof(s->name), "自选测试%02d", i);
        s->kind = ASSET_STOCK;
    }
    CHECK(dash_config_save(&cfg) == ESP_OK);
    for (int i = 0; i < cfg.count; ++i) {
        if (i == 1) continue;
        time_t asof = i == 0 ? MARKET_CLOSE - 86400 : i == cfg.count - 1 ? MARKET_CLOSE + 3 : MARKET_CLOSE;
        publish_watch(cfg.watch[i].symbol, asof, 100 + i, i == 0 ? 90 : i == 2 ? NAN : 100);
    }
    dash_quotes_checkpoint();
}

static void supply_minutes(int index) {
    static const int minutes[] = {0, 6, 12, 24, 36, 48, 60, 72, 84, 96, 108, 120, 210, 223, 239, 265, 281, 299, 314, 330};
    static const int offsets[] = {-8, -5, -6, -2, 1, 3, -1, 2, 4, 1, 3, 6, 4, 2, -1, 3, 5, 3, 1, 0};
    dash_watch_spark_t *s = &spark_fixture[index].data;
    strcpy(spark_fixture[index].symbol, cfg.watch[index].symbol);
    s->count = sizeof(minutes) / sizeof(minutes[0]);
    for (int k = 0; k < s->count; ++k) {
        s->points[k].asof = MARKET_CLOSE - (330 - minutes[k]) * 60;
        s->points[k].price = 100 + index + (index % 2 ? 1 : -1) * offsets[k] * 0.125;
    }
}

static void expect_watch_minutes(int index, const dash_watch_spark_t *s, unsigned color) {
    lv_obj_t *line = find_class(find_action(screen, cfg.watch[index].name), &lv_line_class);
    CHECK(line && lv_line_get_point_count(line) == s->count);
    CHECK(lv_color_eq(lv_obj_get_style_line_color(line, 0), lv_color_hex(color)));
    const lv_point_precise_t *p = lv_line_get_points(line);
    double low = s->points[0].price, high = low;
    for (int k = 1; k < s->count; ++k) { low = fmin(low, s->points[k].price); high = fmax(high, s->points[k].price); }
    time_t first = s->points[0].asof, span = s->points[s->count - 1].asof - first;
    for (int k = 0; k < s->count; ++k) {
        CHECK(p[k].x == 1 + (s->points[k].asof - first) * 81 / span);
        CHECK(p[k].y == (high == low ? 14 : 25 - (int)lround((s->points[k].price - low) / (high - low) * 22)));
    }
}

static void check_watch_view(void) {
    lv_obj_t *body = scroll_body(find_action(screen, cfg.watch[0].name));
    lv_area_t view = bounds(body);
    size_t visible = 0;
    for (int i = 0; i < cfg.count; ++i) {
        lv_area_t row = bounds(find_action(body, cfg.watch[i].name));
        bool intersects = row.y2 >= view.y1 && row.y1 <= view.y2;
        size_t j = 0;
        while (j < spark_view_count && strcmp(spark_view[j], cfg.watch[i].symbol)) ++j;
        CHECK(intersects == (j < spark_view_count));
        if (intersects) ++visible;
    }
    CHECK(visible == spark_view_count);
    int last_y = -D_SCREEN_SIZE;
    for (size_t j = 0; j < spark_view_count; ++j) {
        char code[16]; snprintf(code, sizeof(code), "SZ.%s", spark_view[j] + 2);
        int y = bounds(action_of(find_label(body, code))).y1;
        CHECK(y > last_y); last_y = y;
    }
}

static void watch_reload(void) {
    CHECK(cfg.count == DASH_WATCH_MAX && cfg.sort_by_change);
    const int last = cfg.count - 1, penultimate = last - 1;
    supply_minutes(last); supply_minutes(0); supply_minutes(1); supply_minutes(2);
    --spark_fixture[2].data.count; /* One afternoon observation is followed by the cached closing quote. */
    net.wifi_configured = net.online = true;
    CHECK(dash_ui_start() == ESP_OK && !spark_view_count);
    tap_action("自选");
    CHECK(find_action(screen, "涨幅 ↓") && !strcmp(spark_view[0], cfg.watch[last].symbol));
    check_watch_view(); expect_watch_minutes(last, &spark_fixture[last].data, D_RED);
    CHECK(!find_class(find_action(screen, cfg.watch[penultimate].name), &lv_line_class));
    uint64_t quotes = dash_quotes_generation();
    unsigned reads = quote_reads;
    supply_minutes(penultimate); ++spark_generation; pump(800);
    CHECK(quote_reads == reads && dash_quotes_generation() == quotes);
    expect_watch_minutes(penultimate, &spark_fixture[penultimate].data, D_RED);

    tap_action("涨幅 ↓"); check_watch_view();
    tap_action("涨幅 ↑"); check_watch_view();
    CHECK(find_action(screen, "手动顺序") && !strcmp(spark_view[0], cfg.watch[0].symbol) && quote_reads == reads);
    expect_watch_minutes(0, &spark_fixture[0].data, D_MUTED); /* Stale quote, with a usable previous close on the wrong date. */
    expect_watch_minutes(1, &spark_fixture[1].data, D_MUTED); /* No quote at all. */
    dash_watch_spark_t merged = spark_fixture[2].data;
    merged.points[merged.count++] = (dash_spark_point_t){MARKET_CLOSE, 102};
    expect_watch_minutes(2, &merged, D_MUTED); /* Same-day quote without previous close. */
    unsigned reports = spark_reports, gets = spark_reads;
    reads = quote_reads; pump(2400);
    CHECK(reports == spark_reports && gets == spark_reads && reads == quote_reads);
    swipe(190, 345, 190, 115); check_watch_view();
    CHECK(spark_reports > reports && quote_reads == reads && dash_quotes_generation() == quotes);
    CHECK(spark_reads - gets < spark_view_count); /* The overlapping rows already have this generation. */
    lv_obj_t *row = find_action(screen, cfg.watch[last].name);
    int last_y = reveal(row).y1; check_watch_view();
    CHECK(!strcmp(spark_view[spark_view_count - 1], cfg.watch[last].symbol));
    tap_action(cfg.watch[last].name);
    CHECK(page == PAGE_DETAIL && !strcmp(active_symbol, cfg.watch[last].symbol) && !spark_view_count);
    key(INPUT_BACK); CHECK(page == PAGE_WATCH); check_watch_view();
    row = find_action(screen, cfg.watch[last].name);
    CHECK(bounds(row).y1 == last_y && lv_obj_get_scroll_bottom(scroll_body(row)) == 0);
    expect_watch_minutes(last, &spark_fixture[last].data, D_RED);
    key(INPUT_POWER); CHECK(!view_awake && !spark_view_count);
    key(INPUT_POWER); CHECK(view_awake); check_watch_view(); pump(300);

    /* Evict the minute feed entry, move the last security to the head and trim the list. */
    spark_fixture[last].symbol[0] = 0; ++spark_generation;
    cfg.watch[0] = cfg.watch[last]; cfg.count = 2;
    CHECK(dash_config_save(&cfg) == ESP_OK); pump(800);
    check_watch_view(); expect_watch_minutes(0, &spark_fixture[last].data, D_RED);
    CHECK(!find_action(screen, cfg.watch[penultimate].name));
    time_t next_open = MARKET_CLOSE + 86400 - 330 * 60;
    publish_watch(cfg.watch[1].symbol, next_open, 108, 101); pump(800);
    ++spark_generation; pump(800); /* The feed can still have yesterday's minute curve. */
    CHECK(!find_class(find_action(screen, cfg.watch[1].name), &lv_line_class));
    publish_watch(cfg.watch[1].symbol, next_open + 60, 107, 101); pump(800);
    dash_watch_spark_t today = {.count = 2, .points = {{next_open, 108}, {next_open + 60, 107}}};
    expect_watch_minutes(1, &today, D_RED);

    dash_watch_spark_t *feed = &spark_fixture[1].data;
    *feed = (dash_watch_spark_t){.count = 2, .points = {{next_open, 108}, {next_open + 120, 109}}};
    ++spark_generation; pump(800);
    today.points[today.count++] = feed->points[1];
    expect_watch_minutes(1, &today, D_RED); /* Keep the observed price between two real minute points. */
    feed->count = DASH_SPARK_POINTS;
    double path[DASH_SPARK_POINTS + 3];
    for (int k = 0; k < feed->count; ++k) {
        path[k] = 100 + k;
        feed->points[k] = (dash_spark_point_t){next_open + 60 * k, path[k]};
    }
    ++spark_generation; pump(800);
    path[20] = 122; path[21] = 115; path[22] = 124;
    for (int k = 20; k < 23; ++k) {
        publish_watch(cfg.watch[1].symbol, next_open + 60 * k, path[k], 101); pump(800);
    }
    lv_obj_t *line = find_class(find_action(screen, cfg.watch[1].name), &lv_line_class);
    CHECK(line && lv_line_get_point_count(line) == 20);
    const lv_point_precise_t *points = lv_line_get_points(line);
    bool included[23] = {false};
    int k = 0;
    for (int j = 0; j < 20; ++j) {
        while (k < 23 && points[j].x != 1 + k * 81 / 22) ++k;
        CHECK(k < 23 && points[j].y == 25 - (int)lround((path[k] - 100) / 24 * 22));
        included[k++] = true;
    }
    CHECK(included[0] && included[19] && included[20] && included[21] && included[22]);
    printf("PASS cold saved default and %d watch rows, single close, neutral missing/stale quotes, viewport, last row detail/back, sleep/wake, change of source day and live swings after a full minute curve\n", DASH_WATCH_MAX);
}

static void check_portfolio_list_style(void) {
    dash_portfolio_t pf; dash_portfolio_get(&pf);
    lv_obj_t *hero = lv_obj_get_parent(find_label(screen, "持仓总市值"));
    reveal(hero);
    lv_area_t sort = bounds(find_action(screen, sort_titles[pf.sort_mode]));
    lv_area_t col = bounds(find_action(screen, col_titles[pf.col_mode]));
    CHECK(sort.x1 == bounds(hero).x1 && col.x2 == bounds(hero).x2 && sort.y1 == col.y1);
    CHECK(lv_area_get_width(&sort) < 150 && lv_area_get_width(&col) < 150);
    /* The overview scenario ends with return sort, weight column and privacy enabled. */
    lv_obj_t *first = holding_row(1), *second = holding_row(3);
    check_black_row(first, false); check_black_row(second, true);
    lv_area_t code = bounds(find_label(first, codes[1])), current = bounds(expect_text(first, "268.50"));
    lv_area_t cost = bounds(expect_text(first, "本 ****")), weight = bounds(find_label(first, "仓 "));
    CHECK(code.x2 < current.x1 && current.x2 == cost.x2 && current.y2 < cost.y1 && cost.x2 < weight.x1);
    CHECK(weight.x2 == bounds(first).x2);
    puts("PASS portfolio black rows and single-pixel separators, three aligned columns and compact controls");
}
