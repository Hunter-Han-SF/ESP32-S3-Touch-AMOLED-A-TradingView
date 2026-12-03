/* Portfolio cases share the production store and UI, including the pointer driver, LVGL
 * timers, rasterized charts and file-backed NVS used by the other host scenarios. */
static const struct { security_t security; int shares; int64_t cost; double price, prev; } holdings[] = {
    {{"sh600519", "贵州茅台", ASSET_STOCK}, 100, 14523000, 1481.06, 1465.50},
    {{"sz300750", "宁德时代", ASSET_STOCK}, 500, 2550000, 268.50, 262.41},
    {{"sh510300", "沪深300ETF华泰柏瑞", ASSET_ETF}, 10000, 42100, 4.159, 4.183},
    {{"sh600036", "招商银行", ASSET_STOCK}, 600, 408000, 42.18, 42.66},
    {{"sh113050", "南银转债", ASSET_BOND}, 100, 1152000, 118.520, 117.860},
};
static const int manual_order[] = {4, 3, 0, 2, 1};
static const char *const codes[] = {"SH.600519", "SZ.300750", "SH.510300", "SH.600036", "SH.113050"};
static const char *const sort_titles[] = {"排序 · 市值 ↓", "排序 · 浮盈% ↓", "排序 · 今日盈亏 ↓", "排序 · 手动顺序"};
static const char *const col_titles[] = {"列 · 浮动盈亏", "列 · 当日盈亏", "列 · 市值占比"};

static void save_five(void) {
    dash_portfolio_t pf = {.count = 5, .cash_cent = 5000000};
    for (int j = 0; j < 5; ++j) {
        int i = manual_order[j];
        pf.items[j] = (position_t){.security = holdings[i].security, .shares = holdings[i].shares, .cost_milli = holdings[i].cost};
    }
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
}

static void portfolio_quote(int i, time_t asof, double previous) {
    quote_t q = {.source = "腾讯", .asof = asof, .fetched = asof, .price = holdings[i].price, .previous = previous,
                 .open = NAN, .high = NAN, .low = NAN, .volume = NAN, .amount = NAN};
    strcpy(q.symbol, holdings[i].security.symbol);
    dash_quote_put(&q);
}

static void all_quotes(time_t when) {
    for (int i = 0; i < 5; ++i) portfolio_quote(i, when, holdings[i].prev);
}

static void start_portfolio(void) {
    cfg.count = 1;
    cfg.watch[0] = holdings[0].security;
    CHECK(dash_config_save(&cfg) == ESP_OK);
    net.wifi_configured = net.online = true;
    CHECK(dash_ui_start() == ESP_OK);
    tap_action("持仓");
    CHECK(page == PAGE_PORTFOLIO && view_awake && !active_sectors && !active_symbol[0]);
}

static lv_obj_t *exact_label(lv_obj_t *root, const char *want) {
    if (lv_obj_has_flag(root, LV_OBJ_FLAG_HIDDEN)) return NULL;
    if (lv_obj_check_type(root, &lv_label_class) && !strcmp(lv_label_get_text(root), want)) return root;
    for (unsigned i = 0; i < lv_obj_get_child_count(root); ++i) {
        lv_obj_t *match = exact_label(lv_obj_get_child(root, i), want);
        if (match) return match;
    }
    return NULL;
}

static lv_obj_t *expect_text(lv_obj_t *root, const char *want) {
    lv_obj_t *label = exact_label(root, want);
    if (!label) fprintf(stderr, "Missing exact label '%s'\n", want);
    CHECK(label);
    return label;
}

static lv_obj_t *holding_row(int i) {
    lv_obj_t *row = action_of(find_label(screen, codes[i]));
    CHECK(row);
    return row;
}

static void expect_order(const int order[5]) {
    int y = bounds(holding_row(order[0])).y1;
    for (int j = 0; j < 5; ++j) {
        lv_area_t r = bounds(holding_row(order[j]));
        CHECK(r.y1 == y + 64 * j && lv_area_get_height(&r) == 60);
    }
}

static void check_allocation(bool green_up) {
    const int mv[] = {148106, 134250, 41590, 25308, 11852};
    lv_area_t hero = bounds(lv_obj_get_parent(find_label(screen, "持仓总市值")));
    int accumulated = 0, x0 = 0;
    for (int i = 0; i < 5; ++i) {
        accumulated += mv[i];
        int x1 = accumulated * 400 / 361106;
        uint16_t color = lv_color_to_u16(lv_color_hex((i == 2) != green_up ? D_GREEN : D_RED));
        for (int x = x0 + 1; x < x1 - 1; ++x) CHECK(frame[hero.y1 + 102][hero.x1 + 12 + x] == color);
        x0 = x1;
    }
}

static void idle_portfolio(void) {
    pump(900);
    unsigned frames_before = flushes, qs = quote_reads, configs = config_reads, portfolios = portfolio_reads;
    unsigned revs = revision_reads;
    pump(3000);
    CHECK(revision_reads > revs && flushes == frames_before);
    CHECK(qs == quote_reads && configs == config_reads && portfolios == portfolio_reads);
}

static void portfolio_navigation(void) {
    const char *const names[] = {"时钟", "大盘", "自选", "持仓", "设置"};
    for (int i = 0; i < DASH_TOP_PAGES; ++i) {
        tap_action(names[i]);
        CHECK(page == (page_t)i);
        for (int j = 0; j < DASH_TOP_PAGES; ++j) {
            lv_area_t r = bounds(find_action(screen, names[j]));
            CHECK(r.x1 == D_BODY_X + 86 * j && r.y1 == D_FOOTER_Y && lv_area_get_width(&r) == 80 && lv_area_get_height(&r) == 46);
            uint16_t amber = lv_color_to_u16(lv_color_hex(D_AMBER));
            for (int x = 26; x <= 53; ++x) {
                uint16_t pixel = frame[r.y2 - 3][r.x1 + x];
                CHECK((pixel != 0) == (j == i && x >= 28 && x < 52));
                if (j == i && x > 28 && x < 51) CHECK(pixel == amber);
            }
        }
    }
    for (int i = 0; i < DASH_TOP_PAGES; ++i) { key(INPUT_NEXT); CHECK(page == (page_t)i); }
    for (int i = PAGE_PORTFOLIO; i >= PAGE_CLOCK; --i) { swipe(100, 250, 330, 247); CHECK(page == (page_t)i); }
    tap_action("设置");
    tap_action("摆放模式"); tap_action("换边选页");
    tap_action("按键在右时"); tap_action("持仓");
    CHECK(cfg.edge_page[EDGE_RIGHT] == PAGE_PORTFOLIO);
    key(INPUT_HOME); orient(EDGE_RIGHT);
    CHECK(page == PAGE_PORTFOLIO && edge == EDGE_RIGHT);
    phone_mode(MODE_FIXED); pump(800);
    CHECK(page == PAGE_PORTFOLIO && edge == EDGE_TOP);
    pump(2400);
}

static void phone_hides_and_edits(void) {
    dash_portfolio_t pf;
    dash_portfolio_get(&pf);
    pf.privacy_mask = true;
    pf.cash_cent += 100;
    ++pf.items[2].shares;
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
}

static void phone_changes_cash(void) {
    dash_portfolio_t pf; dash_portfolio_get(&pf);
    pf.cash_cent += 1000;
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
}

static void masked_rows(void) {
    for (int i = 0; i < 5; ++i) {
        char quantity[32];
        snprintf(quantity, sizeof(quantity), "%s · ****", codes[i]);
        lv_obj_t *row = holding_row(i);
        expect_text(row, quantity); expect_text(row, "本 ****"); expect_text(row, "****");
    }
    CHECK(!any("本 1452.30") && !any("10000份") && !any("361,106.00") && !any("10,276"));
}

static void portfolio_cases(const char *frames) {
    start_portfolio();
    portfolio_navigation();
    CHECK(any("暂无持仓记录") && !any("持仓总市值"));
    if (frames) snapshot(frames, "portfolio-empty");
    tap_action("查看手机管理地址");
    CHECK(any("0042") && find_class(screen, &lv_qrcode_class));
    key(INPUT_BACK);
    CHECK(page == PAGE_PORTFOLIO && any("暂无持仓记录"));
    idle_portfolio();

    /* The worker can still report the prior view's healthy source before its first request. */
    save_five();
    for (int i = 0; i < 200 && !any("持仓总市值"); ++i) pump(5);
    expect_text(screen, "持仓总市值 · 仓位 —");
    pump(260); CHECK(!any("正在加载持仓行情"));
    pump(100); CHECK(any("正在加载持仓行情"));
    source_sample = "更新中"; pump(800);
    if (frames) snapshot(frames, "portfolio-loading");
    tap(88, 233); CHECK(page == PAGE_PORTFOLIO);
    source_sample = "报价暂缺"; pump(800);
    CHECK(!any("正在加载持仓行情") && find_action(screen, "重试"));
    expect_text(screen, "持仓总市值 · 仓位 —");
    for (int i = 0; i < 4; ++i) portfolio_quote(i, host_now, holdings[i].prev);
    source_sample = "部分报价暂缺"; pump(800);
    CHECK(!any("正在加载持仓行情") && any("4/5只") && any("源异常"));
    expect_text(screen, "349,254.00"); expect_text(screen, "今日 +4,073 +1.03%");
    expect_text(holding_row(4), "暂无报价"); expect_text(holding_row(4), "—");
    unsigned requests = refreshes; tap_action("重试"); CHECK(refreshes == requests + 1);
    portfolio_quote(4, host_now, holdings[4].prev);
    source_sample = "腾讯"; pump(2400);
    expect_text(screen, "361,106.00"); expect_text(screen, "今日 +4,139 +1.02%");
    expect_text(screen, "浮盈 +10,276 (+2.93%)"); expect_text(screen, "持仓总市值 · 仓位 87.8%");
    expect_text(screen, "5/5只 · 10:00");
    expect_text(holding_row(0), "SH.600519 · 100股"); expect_text(holding_row(0), "本 1452.30");
    expect_text(holding_row(2), "4.159"); expect_text(holding_row(2), "SH.510300 · 10000份");
    expect_text(holding_row(4), "118.520"); expect_text(holding_row(4), "SH.113050 · 100张");
    lv_area_t first = bounds(holding_row(0)), third = bounds(holding_row(2));
    lv_area_t view = bounds(scroll_body(holding_row(0)));
    lv_area_t fourth = bounds(holding_row(3));
    CHECK(first.y1 == view.y1 + 156 && third.y2 <= view.y2 && fourth.y1 <= view.y2 && fourth.y2 > view.y2);
    const int value_order[] = {0, 1, 2, 3, 4}, pnl_order[] = {1, 3, 4, 0, 2}, day_order[] = {1, 0, 4, 2, 3};
    expect_order(value_order); check_allocation(false);
    if (frames) snapshot(frames, "portfolio-overview");
    cfg.green_up = true; CHECK(dash_config_save(&cfg) == ESP_OK); pump(800); check_allocation(true);
    cfg.green_up = false; CHECK(dash_config_save(&cfg) == ESP_OK); pump(800); check_allocation(false);
    idle_portfolio();
    lv_obj_t *first_slot = holding_row(0);
    tap_action(sort_titles[0]); expect_order(pnl_order); CHECK(holding_row(1) == first_slot);
    tap_action(sort_titles[1]); expect_order(day_order);
    tap_action(sort_titles[2]); expect_order(manual_order);
    tap_action(sort_titles[3]); expect_order(value_order); CHECK(holding_row(0) == first_slot);
    tap_action(col_titles[0]); expect_text(holding_row(0), "+1,556"); expect_text(holding_row(0), "+1.06%");
    if (frames) snapshot(frames, "portfolio-day");
    tap_action(col_titles[1]); expect_text(holding_row(0), "14.81万"); expect_text(holding_row(0), "仓 36.0%");
    if (frames) snapshot(frames, "portfolio-weight");
    tap_action(col_titles[2]);
    net.online = false; pump(800);
    expect_text(screen, "离线快照"); expect_text(screen, "361,106.00"); expect_text(screen, "5/5只 · 10:00");
    if (frames) snapshot(frames, "portfolio-offline");
    requests = refreshes; tap_action("重试"); CHECK(refreshes == requests + 1);
    net.online = true; pump(2400); CHECK(!find_action(screen, "重试"));

    tap_action("隐藏"); masked_rows(); check_allocation(false);
    expect_text(screen, "今日 **** +1.02%"); expect_text(screen, "浮盈 **** (+2.93%)");
    expect_text(holding_row(0), "+1.98%"); expect_text(holding_row(0), "1481.06");
    if (frames) snapshot(frames, "portfolio-privacy");
    tap_action(col_titles[0]); masked_rows(); expect_text(holding_row(0), "+1.06%");
    tap_action(col_titles[1]); masked_rows(); expect_text(holding_row(0), "仓 36.0%");
    idle_portfolio();
    tap_action("显示");
    before_pf_replace = phone_hides_and_edits;
    tap_action("隐藏");
    dash_portfolio_t pf; dash_portfolio_get(&pf);
    CHECK(!before_pf_replace && pf.privacy_mask && pf.cash_cent == 5000100 && pf.items[2].shares == 101);
    before_pf_replace = phone_changes_cash; tap_action(sort_titles[0]);
    before_pf_replace = phone_changes_cash; tap_action(col_titles[2]);
    dash_portfolio_get(&pf);
    CHECK(!before_pf_replace && pf.privacy_mask && pf.cash_cent == 5002100 && pf.sort_mode == 1 && pf.col_mode == 0);
    tap_action(col_titles[0]); tap_action(col_titles[1]);
    tap_action("设置"); tap_action("持仓");
    CHECK(find_action(screen, "显示") && find_action(screen, sort_titles[1]) && find_action(screen, col_titles[2]));
    dash_quotes_checkpoint();
    puts("PASS portfolio navigation, empty/pair, loading, five holdings, totals, offline/retry, all sorts/columns, masking, CAS and idle 3000 ms");
}

static void portfolio_reload(void) {
    dash_portfolio_t pf; dash_portfolio_get(&pf);
    CHECK(pf.count == 5 && pf.sort_mode == 1 && pf.col_mode == 2 && pf.privacy_mask && pf.items[2].shares == 101);
    start_portfolio();
    CHECK(find_action(screen, "显示") && find_action(screen, sort_titles[1]) && find_action(screen, col_titles[2]));
    masked_rows(); expect_text(holding_row(0), "仓 36.3%");
    puts("PASS portfolio masked values, saved sort/column and cached quotes after a process restart");
}

static void portfolio_dates(const char *frames) {
    host_now = MARKET_CLOSE; stage_sample = "已收盘";
    save_five(); all_quotes(host_now);
    dash_portfolio_t pf; dash_portfolio_get(&pf);
    pf.items[2].updated_at = MARKET_CLOSE - 3600;
    pf.col_mode = 1; CHECK(dash_portfolio_save(&pf) == ESP_OK);
    start_portfolio();
    expect_text(holding_row(0), "估"); expect_text(screen, "5/5只·含估 · 15:00");
    expect_text(screen, "今日 +4,139 +1.02%");
    uint64_t gen = dash_quotes_generation();
    host_now += 17 * 3600; stage_sample = "开市前"; pump(800);  /* Next Beijing trading day, 08:00. */
    CHECK(gen == dash_quotes_generation() && !any("含估"));
    expect_text(screen, "今日 0.00 +0.00%"); expect_text(screen, "浮盈 +10,276 (+2.93%)");
    for (int i = 0; i < 5; ++i) { expect_text(holding_row(i), "0.00"); expect_text(holding_row(i), "待开盘"); }
    lv_obj_t *old_price = expect_text(holding_row(0), "1481.06");
    CHECK(lv_color_eq(lv_obj_get_style_text_color(old_price, 0), lv_color_hex(D_MUTED)));
    if (frames) snapshot(frames, "portfolio-preopen");
    tap_action("隐藏"); masked_rows(); expect_text(screen, "今日 **** +0.00%"); CHECK(!any("今日 0.00"));
    tap_action("显示");
    host_now += 2 * 3600; stage_sample = "连续竞价"; pump(800);
    expect_text(screen, "今日 0.00 +0.00%"); CHECK(!any("待开盘"));
    portfolio_quote(0, host_now, holdings[0].prev); pump(800);
    expect_text(screen, "今日 +1,556 +0.79%"); expect_text(holding_row(0), "+1.06%"); expect_text(holding_row(1), "0.00");
    portfolio_quote(0, host_now, NAN); pump(800);
    expect_text(screen, "今日 —"); expect_text(holding_row(0), "—");
    all_quotes(host_now); dash_portfolio_get(&pf);
    pf.cash_cent = 0; pf.col_mode = 0;
    pf.items[0].cost_milli = 0; pf.items[1].cost_milli = -12500;
    CHECK(dash_portfolio_save(&pf) == ESP_OK); pump(800);
    expect_text(screen, "今日 +4,139 +1.16%"); expect_text(screen, "浮盈 +47,026 (+14.94%)");
    expect_text(holding_row(4), "本 0.000"); expect_text(holding_row(4), "负成本");
    expect_text(holding_row(3), "本 -1.25"); expect_text(holding_row(3), "负成本");
    for (int i = 0; i < pf.count; ++i) pf.items[i].cost_milli = 0;
    CHECK(dash_portfolio_save(&pf) == ESP_OK); pump(800);
    expect_text(screen, "浮盈 +36.11万 (—)");
    pf.count = 1; pf.items[0].shares = DASH_SHARES_MAX;
    CHECK(dash_portfolio_save(&pf) == ESP_OK); pump(800);
    lv_obj_t *hero = expect_text(screen, "1185200.0万");
    lv_point_t extent;
    lv_text_get_size(&extent, lv_label_get_text(hero), lv_obj_get_style_text_font(hero, 0), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    CHECK(extent.x <= lv_obj_get_width(hero));
    puts("PASS Beijing day rollover without a quote write, pre-open, suspended/unknown previous, intraday estimate, cash, zero and negative costs");
}

static void chart_samples(void) {
    minute_sample = (chart_t){.symbol = "sh600519", .date = "2026-12-02", .period = PERIOD_MINUTE, .count = 242, .fetched = host_now};
    const double anchors[] = {1459.20, 1473, 1442, 1457, 1400, 1434, 1456, 1449, 1489, 1474, 1500, 1475, 1481.06};
    double cumulative = 0;
    for (int i = 0; i < 242; ++i) {
        int slot = i <= 120 ? i : i - 1;
        int m = i <= 120 ? 570 + slot : 780 + slot - 120;
        chart_point_t *p = &minute_sample.points[i];
        snprintf(p->stamp, sizeof(p->stamp), "%02d%02d", m / 60, m % 60);
        int k = slot / 20, offset = slot % 20;
        p->close = anchors[k];
        if (offset) p->close += (anchors[k + 1] - anchors[k]) * offset / 20 + (slot * 7 % 9 - 4) * 0.65;
        p->close = fmin(1500, fmax(1400, p->close));
        cumulative += p->close * 1000;
        p->volume = (i + 1) * 1000; p->amount = cumulative;
    }
    const double closes[] = {1410, 1421, 1417, 1432, 1429, 1442, 1454, 1447, 1461, 1448, 1433, 1422, 1431,
                             1426, 1439, 1452, 1447, 1465, 1476, 1468, 1485, 1477, 1490, 1472, 1481.06};
    for (int n = 0; n < 3; ++n) {
        chart_t *s = &candles[n];
        *s = (chart_t){.symbol = "sh600519", .count = 25, .period = PERIOD_DAY + n, .fetched = host_now};
        time_t date = host_now;
        for (int i = 24; i >= 0; --i) {
            chart_point_t *p = &s->points[i];
            if (n == 2) snprintf(p->stamp, sizeof(p->stamp), "%04d-%02d-02", 2024 + (11+i)/12, (11+i)%12 + 1);
            else {
                CHECK(strftime(p->stamp, sizeof(p->stamp), "%Y-%m-%d", gmtime(&date)) == 10);
                date -= (n == 1 ? 7 : 1) * 86400;
                while (gmtime(&date)->tm_wday == 0 || gmtime(&date)->tm_wday == 6) date -= 86400;
            }
            p->open = i ? closes[i - 1] + (i % 3 - 1) * 2 : 1406;
            p->close = closes[i];
            p->low = fmin(p->open, p->close) - 3;
            p->high = fmax(p->open, p->close) + 4;
        }
        s->points[0].low = 1400; s->points[22].high = 1500;
    }
}

/* The market curve and MA10 also use D_BLUE. Match four blue pixels and three gaps
 * repeatedly on a single scanline in the displayed RGB565 plot. Text is left of this strip. */
static int rendered_cost_y(lv_area_t image) {
    uint16_t blue = lv_color_to_u16(lv_color_hex(D_BLUE));
    int found = -1;
    for (int y = 0; y < D_CHART_PLOT_H; ++y) {
        int words = 0;
        for (int x = 245; x + 6 < D_CHART_PLOT_W; x += 7) {
            bool match = true;
            for (int j = 0; j < 7; ++j) match &= (frame[image.y1 + y][image.x1 + x + j] == blue) == (j < 4);
            words += match;
        }
        if (words >= 16) { CHECK(found < 0); found = y; }
    }
    return found;
}

static lv_area_t expect_cost_line(double cost, double lo, double hi) {
    lv_obj_t *plot = find_class(screen, &lv_image_class), *chart = action_of(plot);
    lv_area_t image = reveal(plot);
    CHECK(chart && lv_area_get_width(&image) == D_CHART_PLOT_W && lv_area_get_height(&image) == D_CHART_PLOT_H);
    int actual = rendered_cost_y(image);
    if (!isfinite(cost)) {
        CHECK(actual == -1 && !find_label(chart, "成本 "));
    } else {
        int expected = D_CHART_PLOT_H - 3 - (int)lround((cost - lo) * (D_CHART_PLOT_H - 5) / (hi - lo));
        char label[40]; snprintf(label, sizeof(label), "成本 %.2f", cost);
        expect_text(chart, label);
        CHECK(actual == expected);
    }
    return image;
}

static uint32_t plot_hash(lv_area_t r) {
    uint32_t hash = 2166136261u;
    for (int y = r.y1; y <= r.y2; ++y)
        for (int x = r.x1; x <= r.x2; ++x) hash = (hash ^ frame[y][x]) * 16777619u;
    return hash;
}

#include "portfolio_detail_layout.inc"

static void portfolio_detail(const char *frames) {
    host_now += 5 * 3600; stage_sample = "已收盘";
    save_five(); chart_samples();
    for (int i = 1; i < 5; ++i) portfolio_quote(i, host_now, holdings[i].prev);
    start_portfolio(); tap_action("贵州茅台");
    CHECK(page == PAGE_DETAIL && !strcmp(active_symbol, "sh600519") && active_period == PERIOD_MINUTE);
    detail_summary("100股", "成本 1452.30", "—", "仓位 —", "—", "—");
    lv_obj_t *plot = find_class(screen, &lv_image_class), *body = scroll_body(plot);
    lv_area_t chart_card = bounds(action_of(plot)), tab = bounds(find_action(body, "月K"));
    CHECK(lv_obj_get_scroll_y(body) == 0 && chart_card.y2 <= bounds(body).y2 && tab.y2 < chart_card.y1);
    CHECK(bounds(find_label(body, "行情时间")).y1 > bounds(body).y2);
    int held_tab_y = detail_tab_offset();
    detail_without_depth(NULL, missing_metrics, minute_sample.fetched);
    quote_t opening = detail_stock_quote(); dash_quote_put(&opening); pump(800);
    detail_summary("100股", "成本 1452.30", "14.81万", "仓位 36.0%", "+2,876", "+1.98%");
    expect_cost_line(1452.30, 1400, 1500);
    if (frames) snapshot(frames, "portfolio-detail-minute");
    for (int i = PERIOD_DAY; i <= PERIOD_MONTH; ++i) {
        key(INPUT_NEXT); CHECK(active_period == (chart_period_t)i);
        expect_cost_line(1452.30, 1400, 1500);
        if (frames && i == PERIOD_DAY) snapshot(frames, "portfolio-detail-day");
    }
    tap_action("日K");
    detail_live_quotes(opening, frames);
    uint64_t gen = dash_quotes_generation();
    candles[0].points[0].low = 1350; pump(800);
    CHECK(gen == dash_quotes_generation()); expect_cost_line(1452.30, 1350, 1500);
    dash_portfolio_t pf; dash_portfolio_get(&pf);
    pf.items[2].cost_milli = 14600000; CHECK(dash_portfolio_save(&pf) == ESP_OK); pump(800);
    CHECK(!any("成本 1452.30")); expect_cost_line(1460, 1350, 1500);
    tap_action("分时");
    lv_area_t image = expect_cost_line(1460, 1400, 1500);
    touch(image.x1 + 255, image.y1 + 35, LV_INDEV_STATE_PRESSED); pump(500);
    CHECK(any("价格 ") && rendered_cost_y(image) >= 0);
    pf.privacy_mask = true; CHECK(dash_portfolio_save(&pf) == ESP_OK); pump(800);
    detail_summary("****", "成本 ****", "****", "仓位 36.0%", "****", "+1.44%");
    expect_cost_line(NAN, 0, 0);
    CHECK(!any("100股") && !any("1460.00") && !any("14.81万") && !any("+2,106"));
    touch(image.x1 + 255, image.y1 + 35, LV_INDEV_STATE_RELEASED); pump(800);
    CHECK(page == PAGE_DETAIL && active_period == PERIOD_MINUTE);
    if (frames) snapshot(frames, "portfolio-detail-private");
    for (int i = PERIOD_MINUTE; i <= PERIOD_MONTH; ++i) {
        if (i != PERIOD_MINUTE) key(INPUT_NEXT);
        expect_cost_line(NAN, 0, 0);
    }
    tap_action("日K");
    uint32_t bare_plot = plot_hash(expect_cost_line(NAN, 0, 0));
    const int64_t invisible[] = {17500000, 12500000, 0, -12500};
    pf.privacy_mask = false;
    for (size_t i = 0; i < sizeof(invisible) / sizeof(invisible[0]); ++i) {
        pf.items[2].cost_milli = invisible[i]; CHECK(dash_portfolio_save(&pf) == ESP_OK); pump(800);
        CHECK(bare_plot == plot_hash(expect_cost_line(NAN, 0, 0)));
    }
    const int limits[] = {1350, 1500};
    for (int i = 0; i < 2; ++i) {
        pf.items[2].cost_milli = limits[i] * DASH_COST_SCALE; CHECK(dash_portfolio_save(&pf) == ESP_OK); pump(800);
        expect_cost_line(limits[i], 1350, 1500);
    }
    candles[2].count = 0; tap_action("月K");
    CHECK(any("K线暂缺 · 点此重试")); expect_cost_line(NAN, 0, 0);
    candles[2].count = 25; pump(800); expect_cost_line(1500, 1400, 1500);
    key(INPUT_BACK); CHECK(page == PAGE_PORTFOLIO);
    tap_action("自选"); tap_action("贵州茅台");
    CHECK(page == PAGE_DETAIL && exact_label(detail_body(), "浮动盈亏"));
    pf.items[2].cost_milli = 14523000; CHECK(dash_portfolio_save(&pf) == ESP_OK); pump(800);
    expect_cost_line(1452.30, 1400, 1500);
    pf.count = 2; CHECK(dash_portfolio_save(&pf) == ESP_OK); pump(800);
    CHECK(!exact_label(detail_body(), "持仓") && !any("浮动盈亏") && !any("100股") && detail_tab_offset() < held_tab_y);
    expect_cost_line(NAN, 0, 0);
    quote_t unheld; CHECK(dash_quote_get("sh600519", &unheld));
    detail_depth(&unheld, minute_sample.fetched);
    save_five(); pump(800); CHECK(detail_tab_offset() == held_tab_y);
    /* Two quotes were pruned with their untracked holdings. Re-adding positions
     * immediately restores the summary, and arriving quotes restore its denominator. */
    detail_summary("100股", "成本 1452.30", "14.81万", "仓位 63.0%", "+2,876", "+1.98%");
    portfolio_quote(1, host_now, holdings[1].prev); portfolio_quote(2, host_now, holdings[2].prev); pump(800);
    detail_summary("100股", "成本 1452.30", "14.81万", "仓位 36.0%", "+2,876", "+1.98%");
    expect_cost_line(1452.30, 1400, 1500);
    key(INPUT_POWER); CHECK(!view_awake);
    dash_portfolio_get(&pf); pf.privacy_mask = true; CHECK(dash_portfolio_save(&pf) == ESP_OK);
    key(INPUT_POWER); CHECK(view_awake); expect_cost_line(NAN, 0, 0);
    key(INPUT_BACK); CHECK(page == PAGE_WATCH);
    pump(250);  /* Let the wake touch guard expire before moving to the index. */
    detail_index_without_depth();
    puts("PASS detail holding summary and RGB565 cost dashes on minute/day/week/month, chart-only update, masked probe/wake, range, zero/negative cost, add/remove while open");
    puts("PASS four quote columns, live five-level depth and RGB565 volume ratios, both palettes, missing levels, no-depth stock/index and scrollable timestamps");
}

static void portfolio_scroll(void) {
    dash_portfolio_t pf = {.count = DASH_POS_MAX};
    for (int i = 0; i < pf.count; ++i) {
        position_t *p = &pf.items[i];
        snprintf(p->security.symbol, sizeof(p->security.symbol), "sh%06d", 600100 + i);
        snprintf(p->security.name, sizeof(p->security.name), "测试%02d", i);
        p->shares = 100; p->cost_milli = 500000;
    }
    CHECK(dash_portfolio_save(&pf) == ESP_OK);
    for (int i = 0; i < pf.count; ++i) put_quote(pf.items[i].security.symbol, 100 - i, 95);
    start_portfolio();
    swipe(200, 345, 200, 105);
    touch(200, 265, LV_INDEV_STATE_PRESSED); touch(200, 250, LV_INDEV_STATE_PRESSED);
    int y = bounds(find_action(screen, "测试01")).y1;
    unsigned reads = quote_reads;
    put_quote(pf.items[5].security.symbol, 200, 95); pump(900);
    CHECK(bounds(find_action(screen, "测试01")).y1 == y && reads == quote_reads);
    touch(200, 250, LV_INDEV_STATE_RELEASED); pump(900);
    CHECK(bounds(find_action(screen, "测试01")).y1 == y && reads < quote_reads);
    CHECK(bounds(find_action(screen, "测试05")).y1 < bounds(find_action(screen, "测试00")).y1);
    char total[24];
    snprintf(total, sizeof(total), "%d/%d只", DASH_POS_MAX, DASH_POS_MAX);
    CHECK(any(total));
    const security_t *last = &pf.items[pf.count - 1].security;
    lv_obj_t *row = find_action(screen, last->name);
    int last_y = reveal(row).y1; idle_portfolio();
    CHECK(lv_obj_get_scroll_bottom(scroll_body(row)) == 0);
    tap_action(last->name); CHECK(page == PAGE_DETAIL && !strcmp(active_symbol, last->symbol));
    key(INPUT_BACK); CHECK(page == PAGE_PORTFOLIO);
    row = find_action(screen, last->name);
    CHECK(bounds(row).y1 == last_y && lv_obj_get_scroll_bottom(scroll_body(row)) == 0);
    pf.count = 2; CHECK(dash_portfolio_save(&pf) == ESP_OK); pump(800);
    CHECK(!any(last->name) && lv_obj_get_scroll_y(scroll_body(find_action(screen, "测试01"))) == 0);
    tap_action("测试01"); CHECK(page == PAGE_DETAIL && !strcmp(active_symbol, "sh600101"));
    printf("PASS %d holdings, touch freeze, stable anchor after quote reorder, last row detail/back and tail removal\n", DASH_POS_MAX);
}
