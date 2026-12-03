/* Included by the portfolio-detail host scenario. All coordinates come from the
 * mounted widgets. Colors and volume widths are read from the display flushes. */
static const char *const stock_metrics[] = {"1459.20", "1500.00", "1400.00", "1465.50", "24.20万股", "3.53亿元"};
static const char *const missing_metrics[] = {"—", "—", "—", "—", "—", "—"};

static quote_t detail_stock_quote(void) {
    const chart_point_t *close = &minute_sample.points[minute_sample.count - 1];
    quote_t q = {.symbol = "sh600519", .source = "腾讯", .asof = host_now - 120, .fetched = host_now - 60,
                 .price = close->close, .previous = 1465.50, .open = 1459.20, .high = 1500, .low = 1400,
                 .volume = close->volume, .amount = close->amount,
                 .ask = {1481.07, 1481.08, 1481.09, 1481.10, 1481.11}, .ask_size = {2400, 1200, 4800, 3600, 600},
                 .bid = {1481.05, 1481.04, 1481.03, 1481.02, 1481.01}, .bid_size = {3000, 1800, 900, 4200, 2100}};
    return q;
}

static lv_obj_t *detail_body(void) {
    lv_obj_t *body = scroll_body(find_class(screen, &lv_image_class));
    CHECK(body && page == PAGE_DETAIL);
    return body;
}

/* Match display text in a visual column or row, including repeated masks and
 * missing values. A label's parent and its order in the tree are immaterial. */
static lv_obj_t *detail_text_at(lv_obj_t *o, lv_area_t zone, const char *needle) {
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return NULL;
    if (lv_obj_check_type(o, &lv_label_class) && strstr(lv_label_get_text(o), needle)) {
        lv_area_t a = bounds(o);
        int x = (a.x1 + a.x2) / 2, y = (a.y1 + a.y2) / 2;
        if (x >= zone.x1 && x <= zone.x2 && y >= zone.y1 && y <= zone.y2) return o;
    }
    for (unsigned i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *found = detail_text_at(lv_obj_get_child(o, i), zone, needle);
        if (found) return found;
    }
    return NULL;
}

static lv_obj_t *detail_expect_at(lv_obj_t *body, lv_area_t zone, const char *value) {
    lv_obj_t *o = detail_text_at(body, zone, value);
    if (!o) fprintf(stderr, "Missing '%s' in (%d,%d)-(%d,%d)\n", value, (int)zone.x1, (int)zone.y1, (int)zone.x2, (int)zone.y2);
    CHECK(o);
    return o;
}

static int detail_pixels(lv_area_t a, uint16_t color, int tolerance) {
    CHECK(a.x1 >= 0 && a.y1 >= 0 && a.x2 < D_SCREEN_SIZE && a.y2 < D_SCREEN_SIZE);
    int count = 0;
    for (int y = a.y1; y <= a.y2; ++y) for (int x = a.x1; x <= a.x2; ++x) {
        uint16_t p = frame[y][x];
        if (abs((p >> 11) - (color >> 11)) <= tolerance && abs(((p >> 5) & 63) - ((color >> 5) & 63)) <= 2 * tolerance &&
            abs((p & 31) - (color & 31)) <= tolerance) ++count;
    }
    return count;
}

static void detail_ink(lv_obj_t *o) {
    lv_area_t a = bounds(o);
    lv_point_t size;
    lv_text_get_size(&size, lv_label_get_text(o), lv_obj_get_style_text_font(o, 0),
                     lv_obj_get_style_text_letter_space(o, 0), 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    CHECK(size.x <= lv_area_get_width(&a));
    CHECK(lv_obj_area_is_visible(o, &a));
    /* The one-pixel caption em dash covers about 90% of its brightest pixels. */
    int pixels = detail_pixels(a, lv_color_to_u16(lv_obj_get_style_text_color(o, 0)), 3);
    if (pixels <= 2) fprintf(stderr, "Only %d text pixels for '%s' at (%d,%d)-(%d,%d)\n", pixels, lv_label_get_text(o),
                             (int)a.x1, (int)a.y1, (int)a.x2, (int)a.y2);
    CHECK(pixels > 2);
}

static int detail_tab_offset(void) {
    lv_obj_t *body = detail_body();
    return bounds(find_action(body, "分时")).y1 - bounds(body).y1 + lv_obj_get_scroll_y(body);
}

static void detail_summary(const char *quantity, const char *cost, const char *value, const char *weight,
                           const char *profit, const char *rate) {
    const char *const titles[] = {"持仓", "市值", "浮动盈亏"};
    const char *const primary[] = {quantity, value, profit}, *const secondary[] = {cost, weight, rate};
    lv_obj_t *body = detail_body();
    reveal(expect_text(body, "贵州茅台"));
    lv_area_t band = bounds(body), tab = bounds(find_action(body, "分时"));
    char price[24] = "--";
    quote_t q;
    if (dash_quote_get(active_symbol, &q)) snprintf(price, sizeof(price), "%.2f", q.price);
    lv_area_t current = bounds(expect_text(body, price));
    lv_area_t title[3];
    for (int i = 0; i < 3; ++i) {
        title[i] = bounds(expect_text(body, titles[i]));
        CHECK(title[i].y1 > current.y2 && title[i].y1 == title[0].y1);
        if (i) CHECK(title[i - 1].x2 < title[i].x1);
    }
    band.y1 = title[0].y1;
    band.y2 = tab.y1 - 1;
    for (int i = 0; i < 3; ++i) {
        lv_area_t col = band;
        if (i) col.x1 = (title[i - 1].x2 + title[i].x1) / 2 + 1;
        if (i < 2) col.x2 = (title[i].x2 + title[i + 1].x1) / 2;
        lv_obj_t *main_value = detail_expect_at(body, col, primary[i]);
        lv_area_t main_bounds = bounds(main_value);
        col.y1 = (main_bounds.y1 + main_bounds.y2) / 2 + 1;
        lv_obj_t *sub_value = detail_expect_at(body, col, secondary[i]);
        detail_ink(main_value); detail_ink(sub_value);
    }
    CHECK(detail_pixels(band, 0, 0) > lv_area_get_width(&band) * lv_area_get_height(&band) * 2 / 3);
    lv_area_t edge_strip = band;
    edge_strip.x2 = edge_strip.x1 + 7;
    CHECK(detail_pixels(edge_strip, lv_color_to_u16(lv_color_hex(D_BLUE)), 0) == 0);
}

/* Check labels and their values in the scrolled chart's own body. In particular,
 * a plotted high, previous close or a coincident order price cannot satisfy a field. */
static lv_obj_t *detail_metrics(const char *const values[6]) {
    static const char *const names[] = {"今开", "最高", "最低", "昨收", "成交量", "成交额"};
    lv_obj_t *body = detail_body(), *chart = action_of(find_class(body, &lv_image_class));
    lv_obj_t *caption[6], *number[6];
    for (int i = 0; i < 6; ++i) caption[i] = expect_text(body, names[i]);
    lv_obj_t *next = find_label(body, "卖盘");
    if (!next) next = expect_text(body, "行情时间");
    lv_area_t view = bounds(body);
    int width = lv_area_get_width(&view), volume_y = bounds(caption[4]).y1;
    CHECK(bounds(chart).y2 < bounds(caption[0]).y1);
    for (int i = 0; i < 6; ++i) {
        int first = i < 4 ? 0 : 4, count = i < 4 ? 4 : 2, col = i - first;
        lv_area_t r = bounds(caption[i]);
        int left = view.x1 + width * col / count, right = view.x1 + width * (col + 1) / count - 1;
        CHECK(r.y1 == bounds(caption[first]).y1 && (r.x1 + r.x2) / 2 >= left && (r.x1 + r.x2) / 2 <= right);
        lv_area_t cell = {left, (r.y1 + r.y2) / 2 + 1, right, (i < 4 ? volume_y : bounds(next).y1) - 1};
        number[i] = detail_expect_at(body, cell, values[i]);
        lv_area_t v = bounds(number[i]);
        CHECK(v.y1 > r.y1 && v.y1 == bounds(number[first]).y1 && v.y2 <= cell.y2);
        CHECK(!strcmp(lv_label_get_text(number[i]), values[i]));
    }
    reveal(number[5]);
    for (int i = 0; i < 6; ++i) { detail_ink(caption[i]); detail_ink(number[i]); }
    return number[5];
}

static void detail_footer(const quote_t *q, time_t chart_stamp, lv_obj_t *after) {
    lv_obj_t *body = detail_body();
    lv_obj_t *times[] = {expect_text(body, "行情时间"), expect_text(body, "设备更新"), expect_text(body, "图表更新")};
    const time_t stamps[] = {q ? q->asof : 0, q ? q->fetched : 0, chart_stamp};
    int gap = bounds(times[0]).y1 - bounds(after).y2;
    CHECK(gap >= 0 && gap <= D_FONT_TEXT_LINE);
    int start = bounds(times[2]).y1, offset = lv_obj_get_scroll_y(body);
    reveal(times[2]);
    lv_area_t view = bounds(body);
    int x = (view.x1 + view.x2) / 2;
    swipe(x, view.y2 - 12, x, view.y1 + 12);
    CHECK(lv_obj_get_scroll_bottom(body) == 0 && lv_obj_get_scroll_y(body) > 0);
    CHECK(start - bounds(times[2]).y1 == lv_obj_get_scroll_y(body) - offset);
    for (int i = 0; i < 3; ++i) {
        lv_area_t r = bounds(times[i]);
        CHECK(r.y1 >= view.y1 && r.y2 <= view.y2);
        if (i) CHECK(bounds(times[i - 1]).y2 < r.y1);
        char value[32];
        if (stamps[i]) {
            time_t local = stamps[i] + 8 * 3600;
            CHECK(strftime(value, sizeof(value), i ? "%m-%d %H:%M:%S" : "%Y-%m-%d %H:%M:%S", gmtime(&local)));
        } else snprintf(value, sizeof(value), "%s", i ? "—" : "暂无报价");
        lv_area_t line = {r.x2 + 1, r.y1, view.x2, r.y2};
        lv_obj_t *v = detail_expect_at(body, line, value);
        if (!i && q) CHECK(strstr(lv_label_get_text(v), q->source));
        if (i == 1 && !net.online && q) CHECK(strstr(lv_label_get_text(v), "离线快照"));
        if (i == 1 && net.online && !strcmp(source_sample, "更新延迟")) CHECK(strstr(lv_label_get_text(v), "更新延迟"));
        detail_ink(times[i]); detail_ink(v);
    }
    CHECK(view.y2 - bounds(times[2]).y2 <= D_FONT_TEXT_LINE);
}

/* Look for a solid, dark side-colored fill across adjacent scanlines. This skips
 * full-strength glyphs, one-pixel antialiasing and the blue-gray separators.
 * The widest run avoids digits painted over the middle of the bar. */
static int depth_width(lv_area_t row, bool green) {
    int widest = 0;
    CHECK(row.x1 >= 0 && row.y1 >= 0 && row.x2 < D_SCREEN_SIZE && row.y2 < D_SCREEN_SIZE);
    for (int y = row.y1; y < row.y2; ++y) {
        int run = 0;
        for (int x = row.x1; x <= row.x2; ++x) {
            uint16_t p = frame[y][x];
            int r = ((p >> 11) & 31) * 255 / 31, g = ((p >> 5) & 63) * 255 / 63, b = (p & 31) * 255 / 31;
            bool tint = green ? (g > r + 8 && g > b && g < 165) : (r > g + 8 && r > b && r < 190);
            if (tint && frame[y + 1][x] == p) { ++run; widest = LV_MAX(widest, run); }
            else run = 0;
        }
    }
    return widest;
}

static void detail_depth(const quote_t *q, time_t chart_stamp) {
    const char *metrics[6]; memcpy(metrics, stock_metrics, sizeof(metrics));
    if (!isfinite(q->previous) || q->previous <= 0) metrics[3] = "—";
    lv_obj_t *body = detail_body(), *last_metric = detail_metrics(metrics);
    lv_obj_t *head[] = {expect_text(body, "卖盘"), expect_text(body, "买盘")};
    CHECK(bounds(head[0]).y1 > bounds(last_metric).y1 && bounds(head[0]).y1 == bounds(head[1]).y1);
    lv_obj_t *last = expect_text(body, "买5");
    detail_footer(q, chart_stamp, last);
    lv_area_t view = bounds(body);
    const int width = lv_area_get_width(&view);
    int span[2][5], capacity[2], centers[5];
    double size[2][5], max_size = 0;
    for (int side = 0; side < 2; ++side) {
        bool buy = side == 1, green = buy == cfg.green_up;
        lv_color_t side_ink = lv_color_hex(green ? D_GREEN : D_RED);
        lv_area_t half = view;
        half.x1 += width * side / 2; half.x2 = view.x1 + width * (side + 1) / 2 - 1;
        CHECK(detail_expect_at(body, half, buy ? "买盘" : "卖盘") == head[side]);
        CHECK(lv_color_eq(lv_obj_get_style_text_color(head[side], 0), side_ink));
        detail_ink(head[side]);
        lv_obj_t *unit = detail_expect_at(body, half, "数量(股)");
        capacity[side] = bounds(unit).x2 - bounds(head[side]).x1 + 1;
        CHECK(capacity[side] >= width * 2 / 5 && capacity[side] <= (width + 1) / 2);
        int pitch = bounds(expect_text(body, buy ? "买2" : "卖4")).y1 - bounds(expect_text(body, buy ? "买1" : "卖5")).y1;
        CHECK(pitch > 0);
        for (int row = 0; row < 5; ++row) {
            int index = buy ? row : 4 - row;
            char rank[16]; snprintf(rank, sizeof(rank), "%s%d", buy ? "买" : "卖", index + 1);
            lv_obj_t *tag = detail_expect_at(body, half, rank);
            lv_area_t a = bounds(tag);
            int cy = (a.y1 + a.y2) / 2;
            if (buy) CHECK(cy == centers[row]); else centers[row] = cy;
            if (row) CHECK(cy > centers[row - 1]);
            lv_area_t line = half;
            line.y1 = cy - pitch / 2; line.y2 = line.y1 + pitch - 1;
            CHECK(line.y1 >= view.y1 && line.y2 <= view.y2);
            double px = buy ? q->bid[index] : q->ask[index];
            double qty = buy ? q->bid_size[index] : q->ask_size[index];
            bool valid = isfinite(px) && px > 0 && isfinite(qty) && qty > 0;
            size[side][row] = valid ? qty : 0;
            span[side][row] = depth_width(line, green);
            char price[24] = "—", quantity[32] = "—";
            if (valid) {
                snprintf(price, sizeof(price), "%.2f", px);
                snprintf(quantity, sizeof(quantity), "%.0f", qty);
                max_size = fmax(max_size, qty);
            } else CHECK(span[side][row] <= 2 && depth_width(line, !green) <= 2);
            line.x1 = a.x2 + 1;
            lv_obj_t *p = detail_expect_at(body, line, price);
            line.x1 = bounds(p).x2 + 1;
            lv_obj_t *s = detail_expect_at(body, line, quantity);
            CHECK(!strcmp(lv_label_get_text(p), price) && !strcmp(lv_label_get_text(s), quantity));
            CHECK(a.x2 < bounds(p).x1 && bounds(p).x2 < bounds(s).x1);
            if (valid) {
                unsigned ink = D_MUTED;
                if (isfinite(q->previous) && q->previous > 0 && px != q->previous)
                    ink = (px > q->previous) == cfg.green_up ? D_GREEN : D_RED;
                CHECK(lv_color_eq(lv_obj_get_style_text_color(p, 0), lv_color_hex(ink)));
            }
            detail_ink(p); detail_ink(s);
        }
    }
    CHECK(max_size > 0);
    for (int side = 0; side < 2; ++side) for (int row = 0; row < 5; ++row) {
        int expected = (int)lround(capacity[side] * size[side][row] / max_size);
        if (abs(span[side][row] - expected) > 3)
            fprintf(stderr, "Depth %s row %d: measured %d px, expected %d px\n", side ? "bid" : "ask", row, span[side][row], expected);
        CHECK(abs(span[side][row] - expected) <= 3);
    }
}

static void detail_without_depth(const quote_t *q, const char *const values[6], time_t chart_stamp) {
    CHECK(!any("卖盘") && !any("买盘") && !any("卖1") && !any("买1"));
    lv_obj_t *last = detail_metrics(values);
    detail_footer(q, chart_stamp, last);
}

static void stroke_sample(const quote_t *q) {
    static const struct { const char *stamp; double change; } ticks[] = {
        {"1129", -20}, {"1130", -20}, {"1300", 20}, {"1301", 20},
        {"1312", -60}, {"1313", 30}, {"1314", -60}, {"1319", 0}, {"1320", 0}, {"1321", 0},
        {"1331", -0.01}, {"1332", 0.09}, {"1333", 0.09}, {"1334", -0.01},
        {"1400", 30}, {"1401", NAN}, {"1402", -60}, {"1500", -20}, {"1501", 20}, {"1502", 20}
    };
    minute_sample = (chart_t){.date = "20261202", .period = PERIOD_MINUTE, .fetched = host_now,
                              .count = sizeof(ticks) / sizeof(ticks[0])};
    strcpy(minute_sample.symbol, q->symbol);
    for (size_t i = 0; i < minute_sample.count; ++i) {
        chart_point_t *p = &minute_sample.points[i];
        strcpy(p->stamp, ticks[i].stamp);
        p->close = q->previous + ticks[i].change;
        p->volume = (i + 1) * 100;
        p->amount = p->volume * (q->previous - 35);
    }
}

/* Post-auction data extends this sample's compressed minute axis to 274. */
static int stroke_x(lv_area_t plot, int slot) {
    return plot.x1 + slot * (lv_area_get_width(&plot) - 1) / 274;
}

static lv_area_t stroke_plot(void) {
    return reveal(find_class(screen, &lv_image_class));
}

/* Hash only the visible trade pixels, so palette or reference changes must leave
 * the exact path intact. Gold VWAP and blue cost dashes have their own pixels. */
static uint32_t check_stroke_path(bool reference, bool green_up) {
    lv_area_t plot = stroke_plot();
    uint16_t up = lv_color_to_u16(lv_color_hex(green_up ? D_GREEN : D_RED));
    uint16_t down = lv_color_to_u16(lv_color_hex(green_up ? D_RED : D_GREEN));
    uint16_t flat = lv_color_to_u16(lv_color_hex(D_FG)), gold = lv_color_to_u16(lv_color_hex(D_AMBER));
    int flat_y = -1, lunch = stroke_x(plot, 120), lunch_points = 0;
    for (int y = plot.y1; y <= plot.y2; ++y) {
        if (frame[y][stroke_x(plot, 140)] == flat) { CHECK(flat_y < 0); flat_y = y; }
    }
    CHECK(flat_y >= 0);
    for (int x = stroke_x(plot, 139); x <= stroke_x(plot, 141); ++x) CHECK(frame[flat_y][x] == flat);
    const int gaps[][2] = {{121, 132}, {180, 182}, {240, 245}};  /* absent, invalid, post-auction */
    uint32_t path = 2166136261u;
    for (int y = plot.y1; y <= plot.y2; ++y) for (int x = plot.x1; x <= plot.x2; ++x) {
        uint16_t p = frame[y][x];
        if (p == up) CHECK(reference && y <= flat_y + 1);
        if (p == down) CHECK(reference && y >= flat_y - 1);
        bool trade = p == up || p == down || p == flat;
        path = (path ^ (uint32_t)trade) * 16777619u;
        if (trade && x == lunch) ++lunch_points;
        if (trade || p == gold) for (size_t g = 0; g < sizeof(gaps) / sizeof(gaps[0]); ++g)
            CHECK(x <= stroke_x(plot, gaps[g][0]) || x >= stroke_x(plot, gaps[g][1]));
    }
    CHECK(lunch_points == 2);  /* Both sides of lunch share x, with no vertical bridge. */
    if (reference) {
        int height = lv_area_get_height(&plot);
        for (int slot = 132; slot <= 133; ++slot) {  /* steep rise then fall, crossing at 2/3 and 1/3 */
            lv_area_t slice = {stroke_x(plot, slot), plot.y1, stroke_x(plot, slot + 1), plot.y2};
            CHECK(detail_pixels(slice, up, 0) > height / 5 && detail_pixels(slice, down, 0) > height / 2);
        }
        /* Both tiny moves occupy the flat row. The first crosses at 10%, the second at 90%. */
        for (int slot = 151; slot <= 153; slot += 2) {
            int a = stroke_x(plot, slot), b = stroke_x(plot, slot + 1);
            CHECK(frame[flat_y][a] == (slot == 151 ? down : up));
            CHECK(frame[flat_y][b] == (slot == 151 ? up : down));
            if (b - a > 1) CHECK(frame[flat_y][(a + b) / 2] == up);
        }
    }
    return path;
}

static void detail_trade_strokes(quote_t opening) {
    chart_t saved = minute_sample;
    stroke_sample(&opening);
    tap_action("分时");
    uint32_t path = check_stroke_path(true, false);
    lv_area_t plot = stroke_plot();
    lv_area_t quiet = {stroke_x(plot, 200), plot.y1, stroke_x(plot, 227), plot.y2};
    int blue = detail_pixels(quiet, lv_color_to_u16(lv_color_hex(D_BLUE)), 0), width = lv_area_get_width(&quiet);
    CHECK(blue > width / 3 && blue < width * 3 / 4 && any("成本 1452.30"));
    CHECK(detail_pixels(plot, lv_color_to_u16(lv_color_hex(D_AMBER)), 0) > 0 && any("黄线均价"));
    cfg.green_up = true; CHECK(dash_config_save(&cfg) == ESP_OK); pump(800);
    CHECK(check_stroke_path(true, true) == path);

    quote_t missing = opening; missing.previous = NAN;
    dash_quote_put(&missing); pump(800);
    CHECK(!any("昨收虚线") && check_stroke_path(false, true) == path);
    dash_quote_put(&opening);
    const char *unmatched[] = {"2026-12-01", "2x0261202", ""};
    for (size_t i = 0; i < sizeof(unmatched) / sizeof(unmatched[0]); ++i) {
        strcpy(minute_sample.date, unmatched[i]); pump(800);
        CHECK(!any("昨收虚线") && check_stroke_path(false, true) == path);
    }

    /* A whole flat session also has a flat VWAP. The observed trades must remain visible. */
    strcpy(minute_sample.date, saved.date);
    for (size_t i = 0; i < minute_sample.count; ++i) {
        chart_point_t *p = &minute_sample.points[i];
        if (isfinite(p->close)) p->close = opening.previous;
        p->amount = p->volume * opening.previous;
    }
    pump(800); plot = stroke_plot();
    int rows = 0, flat_pixels = 0;
    for (int y = plot.y1; y <= plot.y2; ++y) {
        lv_area_t row = {plot.x1, y, plot.x2, y};
        int pixels = detail_pixels(row, lv_color_to_u16(lv_color_hex(D_FG)), 0);
        rows += pixels > 0;
        flat_pixels += pixels;
    }
    CHECK(rows == 1 && flat_pixels >= (int)minute_sample.count / 2 && any("黄线均价"));
    CHECK(!detail_pixels(plot, lv_color_to_u16(lv_color_hex(D_RED)), 0));
    CHECK(!detail_pixels(plot, lv_color_to_u16(lv_color_hex(D_GREEN)), 0));
    minute_sample = saved;
    cfg.green_up = false; CHECK(dash_config_save(&cfg) == ESP_OK); pump(800);
    tap_action("日K");
    puts("PASS visible RGB565 trade strokes, asymmetric crossings, unchanged paths, flat and unknown closes, both palettes, session gaps, VWAP and cost dashes");
}

static void detail_live_quotes(quote_t opening, const char *frames) {
    CHECK(active_period == PERIOD_DAY && !cfg.green_up);
    detail_trade_strokes(opening);
    detail_depth(&opening, candles[0].fetched);
    if (frames) snapshot(frames, "portfolio-detail-depth");

    /* The best bid straddles yesterday's close as the market moves. An invalid
     * ask has a huge quantity, and the largest valid quantity changes sides. */
    quote_t live = opening;
    live.asof = host_now - 30; live.fetched = host_now + 60; live.price = 1465.51;
    for (int i = 0; i < 5; ++i) { live.ask[i] = (146552 + i) / 100.0; live.bid[i] = (146551 - i) / 100.0; }
    live.ask[2] = NAN; live.ask_size[2] = 5000000;
    live.bid_size[1] = 9600; live.bid_size[3] = 0;
    dash_quote_put(&live); pump(800);
    detail_depth(&live, candles[0].fetched);
    CHECK(!any("1481.09") && !any("5000000"));
    cfg.green_up = true; CHECK(dash_config_save(&cfg) == ESP_OK); pump(800);
    detail_depth(&live, candles[0].fetched);
    quote_t no_previous = live; no_previous.previous = NAN;
    source_sample = "更新延迟"; dash_quote_put(&no_previous); pump(800);
    detail_depth(&no_previous, candles[0].fetched);
    source_sample = "腾讯";

    quote_t empty = live;
    for (int i = 0; i < 5; ++i) { empty.ask_size[i] = NAN; empty.bid[i] = 0; }
    dash_quote_put(&empty); pump(800);
    CHECK(lv_obj_get_scroll_bottom(detail_body()) == 0 && !any("更新延迟"));
    detail_without_depth(&empty, stock_metrics, candles[0].fetched);
    if (frames) snapshot(frames, "portfolio-detail-no-depth");
    net.online = false; pump(800);
    detail_without_depth(&empty, stock_metrics, candles[0].fetched);
    net.online = true;

    opening.asof = live.asof; opening.fetched = live.fetched;
    dash_quote_put(&opening); pump(800);
    detail_depth(&opening, candles[0].fetched);
    cfg.green_up = false; CHECK(dash_config_save(&cfg) == ESP_OK); pump(800);
    reveal(expect_text(detail_body(), "贵州茅台"));
}

static void detail_index_without_depth(void) {
    quote_t q = detail_stock_quote();
    strcpy(q.symbol, dash_indices[0].symbol);
    q.price = 3653.22; q.open = 3644.20; q.high = 3660.24; q.low = 3633.30; q.previous = 3674.49;
    q.amount = 123450000000;  /* Even a populated vendor depth/volume field is inapplicable to this index. */
    dash_quote_put(&q);
    tap_action("大盘"); CHECK(page == PAGE_MARKET);
    tap_action(dash_indices[0].name);
    CHECK(page == PAGE_DETAIL && !strcmp(active_symbol, q.symbol) && !exact_label(detail_body(), "浮动盈亏"));
    static const char *const index_metrics[] = {"3644.20", "3660.24", "3633.30", "3674.49", "—", "1234.50亿元"};
    detail_without_depth(&q, index_metrics, 0);
    stroke_sample(&q); pump(800);
    check_stroke_path(true, false);
    uint16_t cyan = lv_color_to_u16(lv_color_hex(D_CYAN));
    CHECK(!detail_pixels(stroke_plot(), cyan, 0));
    key(INPUT_BACK); CHECK(page == PAGE_MARKET);
    lv_area_t plot = stroke_plot();
    CHECK(detail_pixels(plot, cyan, 0) > lv_area_get_height(&plot));
    CHECK(!detail_pixels(plot, lv_color_to_u16(lv_color_hex(D_RED)), 0));
    CHECK(!detail_pixels(plot, lv_color_to_u16(lv_color_hex(D_GREEN)), 0));
}
