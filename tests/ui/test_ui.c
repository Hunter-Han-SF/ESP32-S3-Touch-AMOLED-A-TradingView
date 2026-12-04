#include "host.h"
#include "ui_design.h"
#include "board.h"
#include <math.h>
#include "bsp/esp-bsp.h"

static network_status_t net = {.address = "192.168.4.1", .ap_ssid = "A-Board-ABC234", .pairing_code = "0042"};
static dash_config_t cfg;
static page_t page;
static key_edge_t edge;
static chart_period_t active_period;
static char active_symbol[sizeof(((security_t *)0)->symbol)];
static bool view_awake, active_sectors;
static unsigned sector_transitions, refreshes, chart_reads;
static sector_state_t sector_state = SECTOR_WAITING;
static sector_snapshot_t sector_sample;
static chart_t minute_sample, candles[3];
static const char *stage_sample = "连续竞价", *source_sample = "腾讯";
static board_power_t power = {.usb = true, .battery = true, .percent = 68};
static bool power_valid = true, panel_on;
static uint8_t panel_brightness, first_lit_brightness;
static unsigned saves;
static void (*before_replace)(void), (*before_pf_replace)(void);
static unsigned quote_reads, config_reads, portfolio_reads, revision_reads;
static char spark_view[DASH_SPARK_VISIBLE][10];
static size_t spark_view_count;
static unsigned spark_reports, spark_reads;
static uint32_t spark_generation;
static struct { char symbol[10]; dash_watch_spark_t data; } spark_fixture[DASH_WATCH_MAX];

void dash_watch_spark_view(const char symbols[][10], size_t count) {
    CHECK(count <= DASH_SPARK_VISIBLE && (!count || symbols));
    spark_view_count = count;
    if (count) memcpy(spark_view, symbols, count * sizeof(spark_view[0]));
    ++spark_reports;
}
uint32_t dash_watch_spark_generation(void) { return spark_generation; }
bool dash_watch_spark_get(const char *symbol, dash_watch_spark_t *out) {
    size_t slot = 0;
    while (slot < spark_view_count && strcmp(spark_view[slot], symbol)) ++slot;
    CHECK(slot < spark_view_count);
    ++spark_reads;
    for (size_t i = 0; i < DASH_WATCH_MAX; ++i) {
        if (!strcmp(spark_fixture[i].symbol, symbol)) { *out = spark_fixture[i].data; return true; }
    }
    return false;
}

bool ui_test_quote_get(const char *symbol, quote_t *out) {
    ++quote_reads;
    return dash_quote_get(symbol, out);
}
void ui_test_config_get(dash_config_t *out) { ++config_reads; dash_config_get(out); }
void ui_test_portfolio_get(dash_portfolio_t *out) { ++portfolio_reads; dash_portfolio_get(out); }
void ui_test_revisions(uint32_t *config, uint32_t *portfolio) {
    ++revision_reads;
    dash_store_revisions(config, portfolio);
}
esp_err_t ui_test_portfolio_replace(const dash_portfolio_t *expected, const dash_portfolio_t *candidate) {
    if (before_pf_replace) { before_pf_replace(); before_pf_replace = NULL; }
    return dash_portfolio_replace(expected, candidate);
}

/* The firmware UI calls this wrapper. Phone writes and revision checks use the
 * production store backed by the same file-based NVS mock as the store tests. */
esp_err_t ui_test_replace(const dash_config_t *expected, const dash_config_t *candidate) {
    if (before_replace) { before_replace(); before_replace = NULL; }
    esp_err_t err = dash_config_replace(expected, candidate);
    if (err == ESP_OK) ++saves;
    dash_config_get(&cfg);
    return err;
}
static void phone_mode(orientation_mode_t mode) {
    dash_config_get(&cfg);
    cfg.mode = mode;
    CHECK(dash_config_save(&cfg) == ESP_OK);
    dash_config_get(&cfg);
}
void dash_board_orientation(key_edge_t e) { edge = e; }
void dash_board_screen(bool on, uint8_t brightness) {
    if (on && !panel_on) first_lit_brightness = brightness;
    panel_on = on;
    panel_brightness = on ? brightness : 0;
}
void dash_board_ui_idle(void) {
    host_ui_parked = !panel_on && board_power_saver_active(dash_power_save_mode(), power_valid, &power);
}
void dash_board_ui_resume(void) { host_ui_parked = false; }
bool dash_board_power(board_power_t *out) {
    if (out) *out = power;
    return power_valid;
}
esp_err_t esp_lv_adapter_lock(int32_t timeout_ms) { (void)timeout_ms; return ESP_OK; }
void esp_lv_adapter_unlock(void) {}
void dash_network_status(network_status_t *out) { *out = net; }
void dash_network_setup(void) {}
void dash_data_view(page_t p, const security_t *security, chart_period_t period, bool awake, bool sectors) {
    if (active_sectors != sectors) ++sector_transitions;
    page = p;
    snprintf(active_symbol, sizeof(active_symbol), "%s", security ? security->symbol : "");
    active_period = period;
    view_awake = awake;
    active_sectors = sectors;
}
void dash_data_refresh(void) { ++refreshes; }
const char *dash_market_stage(time_t now) { (void)now; return stage_sample; }
const char *dash_data_status(void) { return source_sample; }
sector_state_t dash_sector_get(sector_snapshot_t *out) {
    if (out) {
        if ((sector_state == SECTOR_READY || sector_state == SECTOR_CACHED) && sector_sample.count)
            *out = sector_sample;
        else memset(out, 0, sizeof(*out));
    }
    return sector_state;
}
bool dash_chart_get(const char *symbol, chart_period_t period, chart_t *out) {
    ++chart_reads;
    CHECK((unsigned)period <= PERIOD_MONTH);
    const chart_t *sample = period == PERIOD_MINUTE ? &minute_sample : &candles[period - PERIOD_DAY];
    if (!out || !sample->count || sample->period != period || strcmp(symbol, sample->symbol)) return false;
    *out = *sample;
    return true;
}

#include "placement_cases.inc"

static void first_connection(bool delayed) {
    net.setup_ap = true;
    CHECK(dash_ui_start() == ESP_OK && !view_awake && !active_sectors && any("0042"));
    net.online = true;  /* provisional router IP before credentials are saved */
    pump(800);
    CHECK(any("0042") && !any("Wi-Fi 已连接"));
    net.wifi_configured = true;
    if (delayed) {
        net.online = false;
        pump(800);
        CHECK(page == PAGE_MARKET && !any("0042") && !any("Wi-Fi 已连接"));
        net.online = true;
        pump(800);
        CHECK(!any("Wi-Fi 已连接"));  /* AP still finishing the phone response */
    }
    net.setup_ap = false;
    strcpy(net.address, "10.0.0.7");
    pump(800);
    CHECK(page == PAGE_MARKET && any("Wi-Fi 已连接") && !any("配对码") && !find_class(screen, &lv_qrcode_class));
    CHECK(view_awake && !active_sectors);
    pump(3000);
    CHECK(!any("Wi-Fi 已连接"));
    net.online = false; pump(800);
    net.online = true; pump(800);
    CHECK(!any("Wi-Fi 已连接"));
    puts("PASS first Wi-Fi connection, removal of setup details and one-time status");
}

static void power_cases(void) {
    net.wifi_configured = net.online = true;
    CHECK(dash_ui_start() == ESP_OK);
    pump(800);
    CHECK(panel_on && cfg.power_save == POWER_SAVE_AUTO && panel_brightness == cfg.brightness);
    power.usb = false; power.percent = -1; pump(800);
    CHECK(panel_brightness == 35);
    power.usb = true; pump(800);
    CHECK(panel_brightness == cfg.brightness);
    tap_action("设置"); tap_action("省电模式"); tap_action("开启");
    CHECK(cfg.power_save == POWER_SAVE_ON && panel_brightness == 35);
    key(INPUT_POWER);
    CHECK(!panel_on && !view_awake && host_ui_parked);
    uint32_t tick = lv_tick_get();
    key(INPUT_NEXT); pump(800);
    CHECK(lv_tick_get() == tick && host_ui_parked);
    key(INPUT_POWER);
    CHECK(panel_on && view_awake && !host_ui_parked && page == PAGE_SETTINGS && panel_brightness == 35);
    pump(250);
    tap_action("省电模式"); tap_action("关闭");
    power.usb = false; pump(800);
    CHECK(cfg.power_save == POWER_SAVE_OFF && panel_brightness == cfg.brightness);
    /* Capture the first level sent to the panel, including changes saved by the phone while dark. */
    power.usb = true;
    key(INPUT_POWER);
    cfg.power_save = POWER_SAVE_ON;
    CHECK(dash_config_save(&cfg) == ESP_OK);
    key(INPUT_POWER);
    CHECK(panel_on && first_lit_brightness == 35);
    key(INPUT_POWER);
    CHECK(host_ui_parked);
    cfg.power_save = POWER_SAVE_AUTO; cfg.brightness = 12;
    CHECK(dash_config_save(&cfg) == ESP_OK);
    key(INPUT_POWER);
    CHECK(panel_on && first_lit_brightness == 12 && panel_brightness == 12);
    puts("PASS automatic battery/USB brightness, forced saver, PWR wake and first brightness after phone edits while dark");
}

static void clock_and_keys(const char *frames) {
    tap_label("时钟");
    CHECK(page == PAGE_CLOCK && !any("BOOT 返回     PWR 息屏"));
    CHECK(any("10:00") && any("12月2日") && any("星期三") && any("三大指数") && any("暂无报价"));
    const double prices[] = {3667.88, 11022.25, 2402.16};
    const double previous[] = {3673.75, 11153.86, 2392.35};
    quote_t q = {.fetched = 1796176800, .source = "腾讯"};
    for (int i = 0; i < 3; ++i) {
        strcpy(q.symbol, dash_indices[i].symbol);
        q.price = prices[i];
        q.previous = previous[i];
        q.asof = q.fetched - (i == 0 ? 180 : 60);
        dash_quote_put(&q);
        pump(800);
        if (i == 1) CHECK(any("最近行情 12-02 09:59") && any("12-02 09:57") && any("暂无报价"));
    }
    CHECK(any("3667.88") && any("11022.25") && any("2402.16") && !any("暂无报价"));
    lv_area_t clock = bounds(find_label(screen, "10:00"));
    CHECK(clock.x2 < bounds(find_label(screen, "12月2日")).x1);
    const char *points[] = {"3667.88", "11022.25", "2402.16"};
    int previous_right = 0;
    for (int i = 0; i < 3; ++i) {
        lv_area_t title = bounds(find_label(screen, dash_indices[i].name));
        lv_area_t value = bounds(find_label(screen, points[i]));
        CHECK(title.x1 == value.x1 && title.y2 < value.y1 && previous_right < value.x1);
        previous_right = value.x2;
    }
    strcpy(q.symbol, dash_indices[0].symbol);
    q.price = prices[0]; q.previous = previous[0];
    dash_quote_put(&q);
    net.online = false; pump(800);
    CHECK(any("离线快照 12-02 09:59") && !any("12-02 09:57"));
    net.online = true;
    const struct { bool valid; board_power_t sample; const char *label; } cases[] = {
        {true, {.battery = true, .percent = 68}, "电量 68%"},
        {true, {.usb = true, .battery = true, .charging = true, .percent = 68}, "充电中 68%"},
        {true, {.usb = true, .percent = -1}, "USB 供电"},
        {true, {.usb = true, .battery = true, .percent = -1}, "电量待获取"},
        {true, {.battery = true, .percent = 0}, "电量 0%"},
        {true, {.usb = true, .battery = true, .percent = 100}, "电量 100%"},
        {false, {.percent = -1}, "电量待获取"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        power_valid = cases[i].valid;
        power = cases[i].sample;
        pump(800);
        lv_obj_t *status = find_label(screen, cases[i].label);
        lv_area_t line = bounds(status), stage = bounds(find_label(screen, "连续竞价"));
        CHECK(stage.y1 == line.y1 && stage.x2 < line.x1 && !strstr(lv_label_get_text(status), "10:00"));
        CHECK(line.y2 < bounds(find_label(screen, "10:00")).y1);
        if (i == 1 && frames) snapshot(frames, "clock-charging");
    }
    key(INPUT_NEXT);
    CHECK(page == PAGE_MARKET);
    tap_label(dash_indices[0].name);
    CHECK(page == PAGE_DETAIL && !any("BOOT 返回     PWR 息屏"));
    key(INPUT_NEXT);
    CHECK(page == PAGE_DETAIL && active_period == PERIOD_DAY);
    key(INPUT_BACK);
    CHECK(page == PAGE_MARKET);
    tap_action("设置");
    CHECK(!any("BOOT 返回 /") && !any("PWR 息屏或唤醒") && !any("KEY 翻页或切周期"));
    tap_action("摆放模式");
    CHECK(find_action(screen, "换边选页") && !any("BOOT 返回     PWR 息屏"));
    key(INPUT_NEXT);
    CHECK(page == PAGE_SETTINGS && find_action(screen, "摆放模式"));
    const int seconds[] = {1, 3, 5, 10, 30};
    for (size_t i = 0; i < sizeof(seconds) / sizeof(seconds[0]); ++i) {
        lv_obj_t *row = find_action(screen, "刷新间隔");
        int row_y = reveal(row).y1;
        tap_action("刷新间隔");
        char selected[12], next[12];
        snprintf(selected, sizeof(selected), "%u 秒", (unsigned)cfg.refresh_sec);
        lv_obj_t *current = find_action(screen, selected);
        CHECK(current && lv_color_eq(lv_obj_get_style_bg_color(current, 0), lv_color_hex(0x302b1a)));
        snprintf(next, sizeof(next), "%d 秒", seconds[i]);
        tap_action(next);
        row = find_action(screen, "刷新间隔");
        CHECK(row && bounds(row).y1 == row_y && find_label(row, next));
        CHECK(cfg.refresh_sec == seconds[i]);
    }
    tap_action("手机管理");
    CHECK(any("配对码") && find_class(screen, &lv_qrcode_class));
    reveal(find_label(screen, "KEY 翻页或切周期"));
    CHECK(bounds(find_label(screen, "BOOT 返回 /")).y1 < bounds(find_label(screen, "PWR 息屏或唤醒")).y1);
    CHECK(bounds(find_label(screen, "PWR 息屏或唤醒")).y1 < bounds(find_label(screen, "KEY 翻页或切周期")).y1);
    tap_action("返回");
    int touch_row = reveal(find_action(screen, "九点触控")).y1;
    tap_action("九点触控");
    CHECK(any("请点亮色数字 1"));
    for (char digit[] = "1"; digit[0] <= '9'; ++digit[0]) tap_action(digit);
    CHECK(any("9/9 触点通过"));
    key(INPUT_BACK);
    CHECK(bounds(find_action(screen, "九点触控")).y1 == touch_row);
    puts("PASS clock quotes and battery states, key guide, five refresh intervals, phone management and nine touch targets");
}

/* Same frozen close and intraday vertices as the HTML market preview at t=0. */
enum { MARKET_CLOSE = 1796108400 };  /* 2026-12-01 15:00 Asia/Shanghai */

static void put_quote(const char *symbol, double price, double previous) {
    quote_t q = {.source = "腾讯", .asof = MARKET_CLOSE, .fetched = MARKET_CLOSE,
                 .price = price, .previous = previous, .open = NAN, .high = NAN,
                 .low = NAN, .volume = NAN, .amount = NAN};
    strcpy(q.symbol, symbol);
    dash_quote_put(&q);
}

static void market_fixture(void) {
    static const struct { security_t security; double price, previous; } watch[] = {
        {{"sh600519", "贵州茅台", ASSET_STOCK}, 1481.06, 1465.50},
        {{"sz300308", "中际旭创", ASSET_STOCK}, 168.90, 153.55},
        {{"sz300750", "宁德时代", ASSET_STOCK}, 268.50, 262.41},
        {{"sh688981", "中芯国际", ASSET_STOCK}, 98.77, 97.94},
        {{"sh600900", "长江电力", ASSET_STOCK}, 28.36, 28.30},
        {{"sh510300", "沪深300ETF华泰柏瑞", ASSET_ETF}, 4.159, 4.183},
        {{"sz000001", "平安银行", ASSET_STOCK}, 12.16, 12.22},
        {{"sh600036", "招商银行", ASSET_STOCK}, 42.18, 42.66},
        {{"sz002230", "科大讯飞", ASSET_STOCK}, 58.42, 59.60},
    };
    cfg.count = sizeof(watch) / sizeof(watch[0]);
    for (int i = 0; i < cfg.count; ++i) cfg.watch[i] = watch[i].security;
    CHECK(dash_config_save(&cfg) == ESP_OK);
    dash_config_get(&cfg);
    for (int i = 0; i < cfg.count; ++i) put_quote(watch[i].security.symbol, watch[i].price, watch[i].previous);
    put_quote(dash_indices[0].symbol, 3653.22, 3674.49);
    put_quote(dash_indices[1].symbol, 11034.14, 11153.74);
    put_quote(dash_indices[2].symbol, 2422.30, 2412.10);

    static const double anchors[] = {3644.20, 3654.60, 3649.18, 3660.24, 3652.10, 3658.18, 3646.10,
                                     3649.74, 3633.30, 3644.96, 3640.06, 3658.22, 3653.22};
    minute_sample = (chart_t){.symbol = "sh000001", .date = "2026-12-01", .period = PERIOD_MINUTE,
                              .count = 242, .fetched = MARKET_CLOSE};
    for (int i = 0; i < (int)minute_sample.count; ++i) {
        /* Both 11:30 and 13:00 occupy slot 120 on the compressed trading axis. */
        int slot = i <= 120 ? i : i - 1;
        int minute = i <= 120 ? 570 + slot : 780 + slot - 120;
        chart_point_t *point = &minute_sample.points[i];
        snprintf(point->stamp, sizeof(point->stamp), "%02d%02d", minute / 60, minute % 60);
        int k = slot / 20;
        point->close = anchors[k];
        if (slot % 20) point->close += (anchors[k + 1] - anchors[k]) * (slot % 20) / 20;
    }
    sector_sample = (sector_snapshot_t){.count = 9, .asof = MARKET_CLOSE, .fetched = MARKET_CLOSE, .rows = {
        {"BK1201", "电子",      2.36, 2213.40e8, MARKET_CLOSE},
        {"BK1036", "半导体",    3.18, 1568.20e8, MARKET_CLOSE},
        {"BK1207", "计算机",    1.07, 1184.60e8, MARKET_CLOSE},
        {"BK1205", "机械设备", -0.64,  864.20e8, MARKET_CLOSE},
        {"BK1215", "通信",      1.85,  837.10e8, MARKET_CLOSE},
        {"BK0448", "通信设备", -1.72,  743.40e8, MARKET_CLOSE},
        {"BK1206", "基础化工", -0.21,  664.60e8, MARKET_CLOSE},
        {"BK0459", "元件",      0.00,  616.30e8, MARKET_CLOSE},
        {"BK0733", "软件开发", -3.08,  569.70e8, MARKET_CLOSE},
    }};
}

static void check_market_panel(bool heat) {
    CHECK(page == PAGE_MARKET && view_awake && active_sectors == heat && !active_symbol[0]);
    CHECK(any("指数行情") == !heat && any("板块热力") == heat);
}

static void check_page_markers(bool heat) {
    unsigned changes = sector_transitions, requests = refreshes;
    for (int i = 0; i < 2; ++i) {
        int x = D_PAGE_DOT_X + D_PAGE_DOT_SIZE / 2;
        int y = D_PAGE_DOT_Y + D_PAGE_PILL_H / 2 + i * D_PAGE_DOT_GAP;
        CHECK(frame[y][x] != 0);
        CHECK((frame[y - 4][x] != 0) == (i == (int)heat));  /* pill vs dot */
        tap(x, y);
        check_market_panel(heat);
    }
    const char *title = heat ? "板块热力" : "指数行情";
    CHECK(!action_of(find_label(screen, title)));
    tap_label(title);
    check_market_panel(heat);
    CHECK(changes == sector_transitions && requests == refreshes);
}

static void check_index_layout(void) {
    const char *const prices[] = {"3653.22", "11034.14", "2422.30"};
    const char *const percents[] = {"-0.58%", "-1.07%", "+0.42%"};
    lv_obj_t *body = scroll_body(find_action(screen, dash_indices[0].name));
    lv_area_t view = bounds(body), nav = bounds(find_action(screen, "大盘"));
    CHECK(view.x1 == 28 && view.y1 == 52 && lv_area_get_width(&view) == 424);
    CHECK(nav.y1 == D_FOOTER_Y && nav.y1 - view.y2 == 5 && lv_area_get_height(&view) == D_BODY_H);
    int previous_right = view.x1 - 1;
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *card = find_action(body, dash_indices[i].name);
        lv_area_t r = bounds(card);
        CHECK(r.y1 == view.y1 && lv_area_get_height(&r) == 94 && r.x1 > previous_right && r.x2 <= view.x2);
        CHECK(find_label(card, prices[i]) && find_label(card, percents[i]) && find_label(card, "12-01 15:00"));
        previous_right = r.x2;
    }
    lv_obj_t *plot = find_class(body, &lv_image_class);
    lv_area_t chart = bounds(action_of(plot)), image = bounds(plot);
    CHECK(chart.y1 - view.y1 == 98 && lv_area_get_height(&chart) == 194);
    CHECK(find_label(body, "上证分时") && find_label(body, "昨收虚线 3674.49"));
    /* Check the rendered price stroke through both sessions, including the lunch boundary. */
    uint16_t stroke = lv_color_to_u16(lv_color_hex(D_CYAN));
    int width = lv_area_get_width(&image);
    for (int quarter = 0; quarter < 4; ++quarter) {
        int left = image.x1 + quarter * width / 4, right = left + width / 4;
        int top = image.y2, bottom = image.y1;
        for (int x = left; x < right; ++x) {
            bool painted = false;
            for (int y = image.y1; y <= image.y2; ++y) {
                if (frame[y][x] != stroke) continue;
                top = LV_MIN(top, y);
                bottom = LV_MAX(bottom, y);
                painted = true;
            }
            CHECK(painted);
        }
        CHECK(bottom - top > 10);
    }
    lv_obj_t *summary = find_action(body, "自选涨跌");
    lv_area_t r = bounds(summary);
    CHECK(r.y1 - view.y1 == 298 && lv_area_get_height(&r) == 49 && r.y2 <= view.y2);
    CHECK(find_label(summary, "12-01") && find_label(summary, "9只有效"));
    CHECK(find_label(summary, "涨5") && find_label(summary, "平0") && find_label(summary, "跌4"));
}

static void check_chart_probe(void) {
    lv_area_t image = bounds(find_class(screen, &lv_image_class));
    int x = image.x1 + (image.x2 - image.x1) * 40 / 240;
    int later_x = image.x1 + (image.x2 - image.x1) * 180 / 240;
    unsigned requests = refreshes, changes = sector_transitions;
    touch(x, image.y2 - 5, LV_INDEV_STATE_PRESSED);
    pump(380);  /* touch() already advanced 35 ms */
    CHECK(!any("点位 3649.18"));
    pump(90);
    CHECK(any("10:10") && any("点位 3649.18"));
    touch(x, image.y1 + 5, LV_INDEV_STATE_PRESSED);  /* exceeds the page-flip distance */
    CHECK(any("点位 3649.18"));
    touch(later_x, image.y1 + 5, LV_INDEV_STATE_PRESSED);
    CHECK(any("14:00") && any("点位 3644.96"));
    touch(later_x, image.y1 + 5, LV_INDEV_STATE_RELEASED);
    check_market_panel(false);
    CHECK(any("上证分时") && !any("点位 3644.96") && changes == sector_transitions && requests == refreshes);
}

static void check_heat_grid(void) {
    /* Magnitude bands of the nine fixed rows at 0.5, 1.5 and 3 percentage points. */
    static const unsigned levels[] = {2, 3, 1, 1, 2, 2, 0, 0, 3};
    CHECK(sector_sample.count == sizeof(levels) / sizeof(levels[0]));
    lv_obj_t *body = scroll_body(find_label(screen, "成交额前九"));
    lv_area_t view = bounds(body);
    for (size_t i = 0; i < sector_sample.count; ++i) {
        const sector_row_t *row = &sector_sample.rows[i];
        lv_obj_t *tile = find_action(body, row->name);
        lv_area_t r = bounds(tile);
        CHECK(r.x1 == view.x1 + D_HEAT_LEFT + (int)(i % 3) * (D_HEAT_TILE_W + D_HEAT_GAP));
        CHECK(r.y1 == view.y1 + D_HEAT_TOP + (int)(i / 3) * (D_HEAT_TILE_H + D_HEAT_GAP));
        char pct[24];
        snprintf(pct, sizeof(pct), "%+.2f%%", row->change_pct);
        CHECK(find_label(tile, pct));
        uint32_t color = D_HEAT_NEUTRAL;
        if (row->change_pct != 0) {
            bool red = cfg.green_up ? row->change_pct < 0 : row->change_pct > 0;
            color = red ? D_HEAT_RED[levels[i]] : D_HEAT_GREEN[levels[i]];
        }
        CHECK(frame[(r.y1 + r.y2) / 2][r.x2 - 4] == lv_color_to_u16(lv_color_hex(color)));
    }
}

static void check_heat_details(void) {
    lv_area_t last = bounds(find_action(screen, "软件开发"));
    for (size_t i = 0; i < sector_sample.count; ++i) {
        const sector_row_t *row = &sector_sample.rows[i];
        tap_action(row->name);
        char amount[40];
        snprintf(amount, sizeof(amount), "%.2f亿", row->turnover / 1e8);
        lv_obj_t *detail = find_label(screen, amount);
        CHECK(detail && strstr(lv_label_get_text(detail), row->name) && bounds(detail).y1 > last.y2);
        check_market_panel(true);
    }
}

static void check_heat_states(void) {
    sector_snapshot_t original = sector_sample;
    lv_area_t empty_slot = bounds(find_action(screen, "软件开发"));
    sector_state = SECTOR_WAITING;
    pump(800);
    CHECK(any("正在加载板块行情") && !any("重新获取") && !any("电子"));
    net.online = false;
    pump(800);
    CHECK(any("板块行情暂缺") && any("离线") && any("重新获取") && !any("12-01 15:00"));
    sector_state = SECTOR_UNAVAILABLE;
    net.online = true;
    pump(800);
    CHECK(any("板块行情暂缺") && !any("正在加载板块行情"));
    unsigned requests = refreshes;
    tap_action("重新获取");
    CHECK(refreshes == requests + 1 && active_sectors);

    sector_state = SECTOR_CACHED;
    sector_sample.fetched += 86400;  /* A recent retrieval cannot replace the source timestamp. */
    pump(800);
    CHECK(any("东财快照 12-01 15:00") && !any("重新获取"));
    check_heat_grid();
    net.online = false;
    sector_state = SECTOR_READY;  /* Disconnect after the last successful result. */
    pump(2400);
    CHECK(any("东财快照 12-01 15:00") && any("离线"));
    tap_action("半导体");
    CHECK(any("1568.20亿"));

    net.online = true;
    sector_sample.count = 1;
    strcpy(sector_sample.rows[0].name, "半导体设备及材料");
    pump(800);
    CHECK(any("东财 12-01 15:00") && !any("软件开发") && !any("1568.20亿") && !any("2213.40亿"));
    tap_label("+2.36%");  /* The tile title can be ellipsized. */
    lv_obj_t *detail = find_label(screen, "2213.40亿");
    CHECK(detail && strstr(lv_label_get_text(detail), sector_sample.rows[0].name));
    CHECK(bounds(detail).y1 > empty_slot.y2);
    CHECK(frame[(empty_slot.y1 + empty_slot.y2) / 2][empty_slot.x2 - 4] == lv_color_to_u16(lv_color_hex(D_HEAT_MISSING)));
    tap((empty_slot.x1 + empty_slot.x2) / 2, (empty_slot.y1 + empty_slot.y2) / 2);
    CHECK(any("2213.40亿") && !any("569.70亿"));
    sector_sample = original;
    pump(800);
}

static void market_cases(const char *frames) {
    market_fixture();
    net.wifi_configured = net.online = true;
    sector_state = SECTOR_READY;
    CHECK(dash_ui_start() == ESP_OK);
    pump(40);
    check_market_panel(false);
    check_index_layout();
    if (frames) snapshot(frames, "market-index");
    check_page_markers(false);
    for (int i = 0; i < 3; ++i) {
        tap_action(dash_indices[i].name);
        CHECK(page == PAGE_DETAIL && !active_sectors && !strcmp(active_symbol, dash_indices[i].symbol));
        key(INPUT_BACK);
        check_market_panel(false);
    }
    tap_action("自选涨跌");
    CHECK(page == PAGE_WATCH && !active_sectors);
    tap_action("大盘");
    check_chart_probe();

    unsigned changes = sector_transitions;
    swipe(180, 180, 180, 310);  /* Already on the upper page. */
    swipe(180, 300, 180, 246);  /* Short vertical movement. */
    swipe(160, 300, 234, 220);  /* Neither axis dominates. */
    check_market_panel(false);
    CHECK(sector_transitions == changes);
    touch(180, 272, LV_INDEV_STATE_PRESSED);  /* Quick swipe starting on the plot. */
    touch(180, 205, LV_INDEV_STATE_PRESSED);
    touch(180, 130, LV_INDEV_STATE_PRESSED);
    touch(180, 72, LV_INDEV_STATE_PRESSED);
    touch(180, 72, LV_INDEV_STATE_RELEASED);
    check_market_panel(true);
    CHECK(sector_transitions == changes + 1 && any("成交额前九") && any("东财 12-01 15:00"));
    check_heat_grid();
    if (frames) snapshot(frames, "market-heat");
    check_page_markers(true);
    swipe(180, 300, 180, 150);  /* Already on the lower page. */
    CHECK(sector_transitions == changes + 1 && !any("2213.40亿"));
    check_heat_details();
    check_heat_states();
    swipe(180, 130, 180, 205);
    check_market_panel(false);
    CHECK(sector_transitions == changes + 2);

    phone_mode(MODE_ROTATE); pump(800);
    orient(EDGE_RIGHT);
    CHECK(edge == EDGE_RIGHT && !any("BOOT 返回     PWR 息屏"));
    check_index_layout();
    check_page_markers(false);
    swipe(180, 300, 180, 205);
    check_market_panel(true);
    check_page_markers(true);
    check_heat_grid();
    key(INPUT_POWER);
    CHECK(!view_awake && page == PAGE_MARKET);
    key(INPUT_POWER);
    check_market_panel(true);
    pump(250);  /* Finish the wake touch guard. */
    key(INPUT_BACK);
    check_market_panel(false);
    swipe(180, 300, 180, 205);
    check_market_panel(true);
    const page_t cycle[] = {PAGE_WATCH, PAGE_PORTFOLIO, PAGE_SETTINGS, PAGE_CLOCK, PAGE_MARKET};
    for (size_t i = 0; i < sizeof(cycle) / sizeof(cycle[0]); ++i) {
        swipe(350, 210, 115, 190);
        CHECK(page == cycle[i] && !active_sectors);
    }
    check_market_panel(false);
    tap_action("设置");
    tap_action("涨跌颜色");
    tap_action("绿涨红跌");
    CHECK(cfg.green_up);
    tap_action("大盘");
    swipe(180, 300, 180, 205);
    check_market_panel(true);
    check_heat_grid();
    puts("PASS market cards and intraday probe, heat gestures and subscriptions, sector detail, cache and offline states, both palettes and orientations");
}

#include "portfolio_cases.inc"
#include "depth_replay.inc"
#include "list_style_cases.inc"

int main(int argc, char **argv) {
    CHECK(argc >= 2 && dash_store_init() == ESP_OK);
    dash_config_get(&cfg);
    const char *frames = argc > 2 ? argv[2] : NULL;
    host_init();
    if (!strcmp(argv[1], "reload")) {
        const page_t expected[] = {PAGE_CLOCK, PAGE_CLOCK, PAGE_WATCH, PAGE_MARKET};
        CHECK(cfg.mode == MODE_ROTATE && cfg.edge == EDGE_TOP && !memcmp(cfg.edge_page, expected, sizeof(expected)));
        puts("PASS saved mappings survive a process restart");
        watch_reload();
    } else if (!strcmp(argv[1], "placement")) { placement_cases(frames); save_watch_close(); }
    else if (!strcmp(argv[1], "market")) { market_cases(frames); watchlist_cases(frames); }
    else if (!strcmp(argv[1], "portfolio")) { portfolio_cases(frames); check_portfolio_list_style(); }
    else if (!strcmp(argv[1], "portfolio-reload")) portfolio_reload();
    else if (!strcmp(argv[1], "portfolio-dates")) portfolio_dates(frames);
    else if (!strcmp(argv[1], "portfolio-detail")) portfolio_detail(frames);
    else if (!strcmp(argv[1], "portfolio-depth-replay")) depth_replay(frames);
    else if (!strcmp(argv[1], "portfolio-scroll")) portfolio_scroll();
    else if (!strcmp(argv[1], "power")) power_cases();
    else if (!strcmp(argv[1], "direct")) first_connection(false);
    else if (!strcmp(argv[1], "delayed")) first_connection(true);
    else {
        CHECK(!strcmp(argv[1], "configured"));
        net.wifi_configured = true;  /* already configured but offline at cold boot */
        CHECK(dash_ui_start() == ESP_OK && page == PAGE_MARKET && !any("配对码"));
        net.online = true; pump(800);
        CHECK(!any("Wi-Fi 已连接"));
        puts("PASS configured cold boot retains normal offline and reconnection behavior");
        clock_and_keys(frames);
    }
    return 0;
}
