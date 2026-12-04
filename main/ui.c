#include "dashboard.h"
#include "board.h"
#include "board_display.h"
#include "refresh.h"
#include "ui_chart.h"
#include "ui_design.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/esp-bsp.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

LV_FONT_DECLARE(dash_font);
LV_FONT_DECLARE(dash_clock_font);
LV_FONT_DECLARE(dash_caption_font);
LV_FONT_DECLARE(dash_watch_title_font);
#if LV_FONT_MONTSERRAT_48
#define BIG &lv_font_montserrat_48
#elif LV_FONT_MONTSERRAT_40
#define BIG &lv_font_montserrat_40
#else
#define BIG &dash_font
#endif
#if LV_FONT_MONTSERRAT_28
#define HERO_NUM &lv_font_montserrat_28
#elif LV_FONT_MONTSERRAT_24
#define HERO_NUM &lv_font_montserrat_24
#else
#define HERO_NUM &dash_font
#endif
#if LV_FONT_MONTSERRAT_24
#define NUMBER &lv_font_montserrat_24
#else
#define NUMBER &dash_font
#endif

enum { WIDTH = D_BODY_W, BG = D_BG, CARD = D_SURFACE, SELECT = 0x302b1a, FG = D_FG,
       GRAY = D_MUTED, GOLD = D_AMBER, RED = D_RED, GREEN = D_GREEN, EST_BG = 0x2d2618 };
static const char *const pages[] = {"时钟", "大盘", "自选", "持仓", "设置", "证券详情"};
static const char *const pf_sort_names[] = {"排序 · 市值 ↓", "排序 · 浮盈% ↓", "排序 · 今日盈亏 ↓", "排序 · 手动顺序"};
static const char *const pf_col_names[] = {"列 · 浮动盈亏", "列 · 当日盈亏", "列 · 市值占比"};
static const char *const periods[] = {"分时", "日K", "周K", "月K"};
static const char *const edges[] = {"按键在上", "按键在左", "按键在右", "按键在下"};
static const struct { const char *name, *help; } modes[] = {
    [MODE_FIXED] = {"固定方向", "选好屏幕方向后，怎么摆都不变。"},
    [MODE_ROTATE] = {"随摆放旋转", "转动设备，画面跟着转，页面不变。"},
    [MODE_EDGE_PAGES] = {"换边选页", "换边摆放，就打开那一边设好的页面。"},
};
static const char *const sources[] = {"自动切换", "腾讯", "新浪"};
static const char *const kinds[] = {"股票", "指数", "ETF", "转债"};
static const char *const weekdays[] = {"日", "一", "二", "三", "四", "五", "六"};

typedef enum { M_NONE, M_PAIR, M_MODE, M_EDGE, M_CONFIRM, M_MAP_TOP, M_MAP_LEFT,
    M_MAP_RIGHT, M_SOURCE, M_REFRESH, M_COLOR, M_BRIGHT, M_SLEEP, M_DIM, M_POWER_SAVE, M_SORT, M_TEST, M_FIRST_SETUP } menu_t;
enum { PF_SORT_MV, PF_SORT_PNL, PF_SORT_DAY, PF_SORT_MANUAL, PF_SORT_COUNT };
enum { PF_COL_PNL, PF_COL_DAY, PF_COL_VAL, PF_COL_COUNT };
enum { LIST_ROW_STEP = 64, WATCH_LIST_Y = 48, PF_LIST_Y = 156, PF_ROW_H = 60,
       WATCH_SPARK_W = 84, WATCH_SPARK_H = 28 };
typedef enum { WATCH_DEFAULT, WATCH_MANUAL, WATCH_DESC, WATCH_ASC } watch_sort_t;
typedef enum { A_NONE, A_BACK, A_REFRESH, A_SETUP, A_MARKET, A_PAIR, A_CHART, A_SHOW_INDEX, A_SHOW_HEAT,
    A_PF_PRIV, A_PF_SORT, A_PF_COL, A_WATCH_SORT,
    A_NAV = 20, A_INDEX = 30, A_PERIOD = 40, A_MENU = 50, A_CHOICE = 80, A_STOCK = 110,
    A_TARGET = A_STOCK + DASH_WATCH_MAX, A_SECTOR = A_TARGET + 9, A_POS = A_SECTOR + DASH_SECTOR_MAX } action_t;
typedef enum { TOUCH_TAP, TOUCH_VERTICAL, TOUCH_HORIZONTAL, TOUCH_PROBE, TOUCH_CANCEL } gesture_t;
typedef struct {
    char symbol[sizeof(((security_t *)0)->symbol)];
    uint8_t preloaded; /* Prefix through the last minute-feed timestamp, including observed gaps. */
    bool checked;
    uint32_t checked_gen;
    dash_watch_spark_t data;
    lv_point_precise_t points[DASH_SPARK_POINTS];
} watch_history_t;
typedef struct {
    lv_obj_t *box, *name, *code, *price, *pct, *spark;
    security_t security;
} row_t;
typedef struct {
    lv_obj_t *box, *name, *est, *sub, *price, *cost, *v1, *v2;
    security_t security;
} pos_row_t;
typedef struct {
    lv_obj_t *title, *status, *body, *watch_sort_lbl;
    lv_obj_t *big, *date, *weekday, *stage, *quote_date, *breadth;
    lv_obj_t *market_marker[2], *breadth_count[3], *breadth_bar[3];
    lv_obj_t *heat_tiles[DASH_SECTOR_MAX], *heat_names[DASH_SECTOR_MAX], *heat_changes[DASH_SECTOR_MAX];
    lv_obj_t *heat_info, *heat_empty, *heat_retry;
    lv_obj_t *index_px[3], *index_pct[3], *index_time[3];
    lv_obj_t *pf_hero, *pf_title, *pf_priv_btn, *pf_priv_lbl, *pf_mv, *pf_day_val, *pf_pnl_val, *pf_meta;
    lv_obj_t *pf_alloc_bg, *pf_alloc[DASH_POS_MAX];
    lv_obj_t *pf_sort_lbl, *pf_col_lbl;
    lv_obj_t *pf_retry, *pf_skeleton;
    pos_row_t pf_rows[DASH_POS_MAX];
    unsigned pf_row_count;
    lv_obj_t *holding_summary, *holding_value[3], *holding_note[3];
    lv_obj_t *chg, *times, *src_time, *get_time, *chart_time, *fields[6], *tabs[4];
    lv_obj_t *book, *book_px[10], *book_size[10], *book_bar[10];
    uint16_t book_width[10];
    double book_peak;
    quote_t detail_quote;
    uint64_t detail_quote_gen;
    time_t detail_chart_stamp;
    const char *detail_status;
    bool detail_checked, detail_has_quote;
    lv_obj_t *options[M_TEST + 1], *netline, *ap, *address, *code, *qr, *confirm, *test_status, *target[9];
    char qr_value[72];
    row_t rows[DASH_WATCH_MAX];
    watch_history_t *watch_history[DASH_WATCH_MAX]; /* Indexed by the configured order. */
    uint64_t watch_quote_gen;
    uint32_t watch_spark_gen, watch_config_rev;
    int64_t watch_day;
    bool watch_online;
    unsigned row_count;
} widgets_t;

typedef struct {
    dash_config_t cfg, fresh, edit;
    dash_portfolio_t pf, pf_fresh, pf_edit;
    network_status_t net;
    lv_obj_t *screen, *frame, *surface;
    ui_chart_t *chart;
    widgets_t w;
    page_t page, origin;
    menu_t menu;
    chart_period_t period;
    const position_t *detail_position;
    security_t selected;
    key_edge_t edge, pending_edge, preview_from;
    bool awake, touched, block_touch, pending, may_map, auto_home;
    bool refresh_due, page_rebuilt, scroll_restore, wake_edge, edge_touched, first_wifi_notice, heat_page, marker_fading;
    bool pf_dirty, pf_preopen, pf_waiting, pf_no_quotes;
    uint32_t active_tick, release_tick, refresh_tick, preview_tick, message_tick, market_page_tick, pf_wait_tick;
    uint64_t pf_quote_gen;
    int64_t pf_session_day;
    sector_snapshot_t sectors;
    char selected_sector[sizeof(((sector_row_t *)0)->code)];
    int scroll[PAGE_DETAIL + 1], menu_scroll, start_scroll, target, tap_action;
    lv_point_t down;
    uint32_t down_tick;
    gesture_t gesture;
    char message[64], anchor[10], pf_anchor[10];
    int anchor_offset, pf_anchor_offset, next_target;
    quote_t watch_q[DASH_WATCH_MAX];
    watch_history_t history[DASH_WATCH_MAX];
    char watch_view[DASH_SPARK_VISIBLE][sizeof(((security_t *)0)->symbol)];
    size_t watch_view_count;
    watch_sort_t watch_sort;
    bool watch_valid[DASH_WATCH_MAX];
    uint8_t order[DASH_WATCH_MAX];
    quote_t pf_q[DASH_POS_MAX];
    bool pf_valid[DASH_POS_MAX];
    uint8_t pf_order[DASH_POS_MAX];
} ui_t;
static ui_t *u;

/* Input can arrive before the first page mounts. The timer and worker below
 * are published under the adapter lock; the FIFO also covers early input. */
typedef struct { board_action_t action; key_edge_t edge; } input_t;
static input_t fifo[32];
static unsigned rd, used, overflow_power;
static lv_timer_t *input_timer;
static TaskHandle_t ui_worker;
static portMUX_TYPE input_lock = portMUX_INITIALIZER_UNLOCKED;

void dash_ui_input(board_action_t action, key_edge_t edge)
{
    /* Called from task context. Serialize enqueue/resume with the worker's
     * last empty-queue check before it parks. A single PWR press must wake it. */
    bool locked = esp_lv_adapter_lock(-1) == ESP_OK;
    portENTER_CRITICAL(&input_lock);
    unsigned last = (rd + used + 31) % 32;
    if (action == INPUT_EDGE && used && fifo[last].action == INPUT_EDGE) fifo[last].edge = edge;
    else if (used < 32) { fifo[(rd + used++) % 32] = (input_t){action, edge}; }
    else if (action == INPUT_POWER) ++overflow_power;
    portEXIT_CRITICAL(&input_lock);
    if (locked) {
        if (input_timer) {
            if (action == INPUT_POWER) dash_board_ui_resume();
            lv_timer_ready(input_timer);
            if (ui_worker) xTaskNotifyGive(ui_worker);
        }
        esp_lv_adapter_unlock();
    }
}

static bool take_input(input_t *out)
{
    portENTER_CRITICAL(&input_lock);
    bool have = used != 0;
    if (have) { *out = fifo[rd]; rd = (rd + 1) % 32; --used; }
    else if (overflow_power) { --overflow_power; *out = (input_t){INPUT_POWER, EDGE_TOP}; have = true; }
    portEXIT_CRITICAL(&input_lock);
    return have;
}

static void text(lv_obj_t *o, const char *s)
{
    if (strcmp(lv_label_get_text(o), s)) lv_label_set_text(o, s);
}

static void print(lv_obj_t *o, const char *fmt, ...)
{
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    text(o, buf);
}

static void ink(lv_obj_t *o, unsigned color)
{
    lv_color_t c = lv_color_hex(color);
    if (!lv_color_eq(lv_obj_get_style_text_color(o, 0), c)) lv_obj_set_style_text_color(o, c, 0);
}

static void visible(lv_obj_t *o, bool show)
{
    if (!o) return;
    bool hidden = lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN);
    if (show && hidden) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else if (!show && !hidden) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static void set_bar_geom(lv_obj_t *o, int x, int w)
{
    if (lv_obj_get_x(o) != x) lv_obj_set_x(o, x);
    if (lv_obj_get_width(o) != w) lv_obj_set_width(o, w);
}

static lv_obj_t *container(lv_obj_t *parent, int x, int y, int w, int h, int action)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    if (action) {
        lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(o, (void *)(intptr_t)action);
    }
    return o;
}

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, unsigned fill, int action)
{
    lv_obj_t *o = container(parent, x, y, w, h, action);
    lv_obj_set_style_bg_color(o, lv_color_hex(fill), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, fill ? 9 : 0, 0);
    return o;
}

static lv_obj_t *label(lv_obj_t *parent, int x, int y, int width, const char *s, unsigned color)
{
    lv_obj_t *o = lv_label_create(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, width, 29);
    lv_label_set_long_mode(o, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_style_text_color(o, lv_color_hex(color), 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text(o, s);
    return o;
}

static lv_obj_t *button(lv_obj_t *parent, int x, int y, int w, int h, const char *s, int action, bool selected)
{
    lv_obj_t *o = box(parent, x, y, w, h, selected ? SELECT : CARD, action);
    lv_obj_t *t = label(o, 0, (h - 26) / 2, w, s, selected ? GOLD : FG);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    return o;
}

static void numeric(lv_obj_t *o, const lv_font_t *font)
{
    lv_obj_set_style_text_font(o, font, 0);
    lv_obj_set_height(o, font->line_height + 2);
}

static lv_obj_t *caption(lv_obj_t *parent, int x, int y, int width, const char *s, unsigned color)
{
    lv_obj_t *o = label(parent, x, y, width, s, color);
    lv_obj_set_style_text_font(o, &dash_caption_font, 0);
    lv_obj_set_height(o, D_FONT_CAPTION_LINE);
    return o;
}

static void fill(lv_obj_t *o, unsigned color)
{
    lv_color_t next = lv_color_hex(color);
    if (!lv_color_eq(lv_obj_get_style_bg_color(o, 0), next)) lv_obj_set_style_bg_color(o, next, 0);
}

static int precision(const security_t *s) { return s->kind == ASSET_ETF || s->kind == ASSET_BOND ? 3 : 2; }

static double change(const quote_t *q)
{
    return q && isfinite(q->previous) && q->previous > 0 && isfinite(q->price) && q->price > 0 ?
           (q->price - q->previous) * 100 / q->previous : NAN;
}

static unsigned change_color(double v)
{
    if (!isfinite(v) || v == 0) return GRAY;
    return (v > 0) == u->cfg.green_up ? GREEN : RED;
}

static void percent(lv_obj_t *o, double pct)
{
    if (isfinite(pct)) print(o, "%+.2f%%", pct);
    else text(o, "--");
    ink(o, change_color(pct));
}

static void price(lv_obj_t *o, double v, int digits)
{
    if (isfinite(v) && v > 0) print(o, "%.*f", digits, v);
    else text(o, "--");
}

static void display_symbol(const security_t *s, char out[16])
{
    snprintf(out, 16, "%s.%s", s->symbol[1] == 'h' ? "SH" : "SZ", s->symbol + 2);
}

static bool cn_tm(time_t t, struct tm *tm)
{
    if (t < 1577836800) return false;
    t += 8 * 3600;
    return gmtime_r(&t, tm) != NULL;
}

static void stamp(char *out, size_t cap, time_t t, const char *fmt)
{
    struct tm tm;
    if (!cn_tm(t, &tm) || !strftime(out, cap, fmt, &tm)) snprintf(out, cap, "—");
}

static void compact_amount(char *out, size_t cap, double v, const char *unit)
{
    if (!isfinite(v) || v < 0) snprintf(out, cap, "—");
    else if (v >= 1e8) snprintf(out, cap, "%.2f亿%s", v / 1e8, unit);
    else if (v >= 1e4) snprintf(out, cap, "%.2f万%s", v / 1e4, unit);
    else snprintf(out, cap, "%.0f%s", v, unit);
}

static void format_grouped(char *out, size_t cap, double v, int decimals, bool force_sign)
{
    if (!isfinite(v)) { snprintf(out, cap, "—"); return; }
    double a = fabs(v);
    char raw[48];
    snprintf(raw, sizeof(raw), "%.*f", decimals, a);
    char *dot = strchr(raw, '.');
    size_t int_len = dot ? (size_t)(dot - raw) : strlen(raw);
    char buf[64];
    size_t pos = 0;
    if (v < -1e-6) buf[pos++] = '-';
    else if (force_sign) buf[pos++] = '+';
    for (size_t i = 0; i < int_len && pos + 2 < sizeof(buf); ++i) {
        if (i && (int_len - i) % 3 == 0) buf[pos++] = ',';
        buf[pos++] = raw[i];
    }
    if (dot) {
        size_t rem = strlen(dot);
        if (pos + rem < sizeof(buf)) { memcpy(buf + pos, dot, rem); pos += rem; }
    }
    buf[pos] = 0;
    snprintf(out, cap, "%s", buf);
}

static void format_compact_money(char *out, size_t cap, double v, bool force_sign)
{
    if (!isfinite(v)) { snprintf(out, cap, "—"); return; }
    double a = fabs(v);
    const char *sign = v < -1e-6 ? "-" : (force_sign ? "+" : "");
    if (a >= 1e6) snprintf(out, cap, "%s%.1f万", sign, a / 1e4);
    else if (a >= 1e5) snprintf(out, cap, "%s%.2f万", sign, a / 1e4);
    else format_grouped(out, cap, v, a >= 1000.0 ? 0 : 2, force_sign);
}

static void portfolio_value(lv_obj_t *label, double value, bool masked)
{
    const lv_font_t *font = HERO_NUM;
    char amount[48];
    if (masked) snprintf(amount, sizeof(amount), "****");
    else if (!isfinite(value)) { snprintf(amount, sizeof(amount), "—"); font = &dash_font; }
    else {
        format_grouped(amount, sizeof(amount), value, 2, false);
        lv_point_t size;
        lv_text_get_size(&size, amount, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (size.x > lv_obj_get_style_width(label, 0)) {
            format_compact_money(amount, sizeof(amount), value, false);
            font = &dash_font;  /* The numeric face has no glyph for 万. */
        }
    }
    if (lv_obj_get_style_text_font(label, 0) != font) numeric(label, font);
    text(label, amount);
}

static const char *unit_label(asset_kind_t kind)
{
    return kind == ASSET_ETF ? "份" : kind == ASSET_BOND ? "张" : "股";
}

static const position_t *find_position(const char *symbol)
{
    if (!symbol || !symbol[0]) return NULL;
    for (int i = 0; i < u->pf.count; ++i) {
        if (!strcmp(u->pf.items[i].security.symbol, symbol)) return &u->pf.items[i];
    }
    return NULL;
}

static void sync_portfolio(void);

static void notify(const char *msg)
{
    snprintf(u->message, sizeof(u->message), "%s", msg);
    u->message_tick = lv_tick_get();
    if (u->w.status) text(u->w.status, msg);
}

static void subscription(void)
{
    dash_data_view(u->page, u->page == PAGE_DETAIL ? &u->selected : NULL, u->period,
                   u->awake && u->menu != M_FIRST_SETUP, u->page == PAGE_MARKET && !u->menu && u->heat_page);
}

static void screen_power(void)
{
    uint8_t b = u->cfg.brightness;
    board_power_t power;
    bool valid = dash_board_power(&power);
    if (b > 35 && board_power_saver_active(u->cfg.power_save, valid, &power)) b = 35;
    if (u->page == PAGE_CLOCK && !u->menu && u->cfg.dim_clock && b > 12) b = 12;
    dash_board_screen(u->awake, b);
}

static bool active_stage(const char *stage)
{
    return stage && ((strstr(stage, "竞价") && !strstr(stage, "竞价收盘")) || strstr(stage, "盘后固定"));
}

static page_t initial_page(void)
{
    struct tm tm;
    time_t now = time(NULL);
    const char *stage = dash_market_stage(now);
    return cn_tm(now, &tm) && !active_stage(stage) && !strstr(stage, "待") ? PAGE_CLOCK : PAGE_MARKET;
}

static void render_page(void);
static void refresh_visible(void);
static void sync_config(void);

static void remember_scroll(void)
{
    if (!u->w.body) return;
    int y = lv_obj_get_scroll_y(u->w.body);
    if (u->menu) { u->menu_scroll = y; return; }
    u->scroll[u->page] = y;
    if (u->page == PAGE_WATCH) {
        if (y >= WATCH_LIST_Y && (unsigned)((y - WATCH_LIST_Y) / LIST_ROW_STEP) < u->w.row_count) {
            int slot = (y - WATCH_LIST_Y) / LIST_ROW_STEP;
            snprintf(u->anchor, sizeof(u->anchor), "%s", u->w.rows[slot].security.symbol);
            u->anchor_offset = (y - WATCH_LIST_Y) % LIST_ROW_STEP;
        } else u->anchor[0] = 0;
    } else if (u->page == PAGE_PORTFOLIO && y >= PF_LIST_Y && (unsigned)((y - PF_LIST_Y) / LIST_ROW_STEP) < u->w.pf_row_count) {
        int slot = (y - PF_LIST_Y) / LIST_ROW_STEP;
        snprintf(u->pf_anchor, sizeof(u->pf_anchor), "%s", u->w.pf_rows[slot].security.symbol);
        u->pf_anchor_offset = (y - PF_LIST_Y) % LIST_ROW_STEP;
    } else if (u->page == PAGE_PORTFOLIO) {
        u->pf_anchor[0] = 0;
    }
}

static void cancel_preview(void)
{
    if (u->menu == M_CONFIRM) {
        u->edge = u->cfg.mode == MODE_FIXED ? u->cfg.edge : u->preview_from;
        dash_board_orientation(u->edge);
    }
}

static void navigate(page_t page)
{
    remember_scroll();
    cancel_preview();
    u->may_map = false;
    u->menu = M_NONE;
    u->page = page;
    if (page == PAGE_MARKET) {
        u->heat_page = false;
        u->market_page_tick = lv_tick_get();
        u->scroll[PAGE_MARKET] = 0;
    }
    if (page != PAGE_DETAIL) u->period = PERIOD_MINUTE;
    subscription();
    render_page();
    screen_power();
}

static void market_panel(bool heat)
{
    if (u->page != PAGE_MARKET || u->menu || u->heat_page == heat) return;
    u->heat_page = heat;
    u->market_page_tick = lv_tick_get();
    u->selected_sector[0] = 0;
    u->scroll[PAGE_MARKET] = 0;
    subscription();
    render_page();
}

static void open_menu(menu_t m)
{
    remember_scroll();
    cancel_preview();
    u->may_map = false;
    u->menu = m;
    if (m == M_TEST) { u->next_target = 0; u->pending = false; }
    u->menu_scroll = 0;
    render_page();
    screen_power();
}

static void show_security(const security_t *s)
{
    u->origin = u->page;
    u->selected = *s;
    u->scroll[PAGE_DETAIL] = 0;
    u->period = PERIOD_MINUTE;
    navigate(PAGE_DETAIL);
}

enum { DETAIL_RULE = 0x29292e, DETAIL_MUTED = 0xa3a3ab, PERIOD_TRACK = 0x151517, PERIOD_ACTIVE = 0x303034 };

static void switch_period(chart_period_t p)
{
    if (u->period == p) return;
    u->period = p;
    subscription();
    for (int i = 0; i < 4; i++) {
        lv_obj_t *tab = u->w.tabs[i];
        fill(tab, i == (int)p ? PERIOD_ACTIVE : PERIOD_TRACK);
        ink(lv_obj_get_child(tab, 0), i == (int)p ? GOLD : DETAIL_MUTED);
    }
    ui_chart_set_period(u->chart, p);
    refresh_visible();
}

static void back(void)
{
    if (u->menu != M_NONE) open_menu(M_NONE);
    else navigate(u->page == PAGE_DETAIL ? u->origin : PAGE_MARKET);
}

static void mount_chart(const security_t *s, int y)
{
    lv_obj_t *p = box(u->w.body, 0, y, WIDTH, UI_CHART_HEIGHT, u->page == PAGE_DETAIL ? BG : CARD, A_CHART);
    ui_chart_mount(u->chart, p, 0, s, u->period, u->page);
}

enum { CLOCK_X = 6, CLOCK_Y = 22, CLOCK_RULE = 0x35353b };

static void clock_page(void)
{
    widgets_t *w = &u->w;
    w->big = label(w->body, CLOCK_X, CLOCK_Y, 265, "", FG);
    numeric(w->big, &dash_clock_font);
    box(w->body, 282, 31, 1, 56, CLOCK_RULE, A_NONE);
    w->date = label(w->body, 298, 28, 126, "", FG);
    w->weekday = label(w->body, 298, 62, 126, "", GRAY);

    lv_obj_t *summary = box(w->body, 0, 140, WIDTH, 189, CARD, A_MARKET);
    lv_obj_set_style_radius(summary, 16, 0);
    label(summary, 15, 11, 106, "三大指数", FG);
    w->quote_date = label(summary, 122, 11, 287, "", GRAY);
    lv_obj_set_style_text_align(w->quote_date, LV_TEXT_ALIGN_RIGHT, 0);
    box(summary, 15, 46, WIDTH - 30, 1, CLOCK_RULE, A_NONE);
    for (int i = 0; i < 3; i++) {
        int x = 14 + i * 139;
        if (i) box(summary, x - 10, 64, 1, 98, CLOCK_RULE, A_NONE);
        label(summary, x, 58, 125, dash_indices[i].name, GRAY);
        w->index_px[i] = label(summary, x, 89, 125, "", FG);
        numeric(w->index_px[i], NUMBER);
        w->index_pct[i] = label(summary, x, 124, 125, "", GRAY);
        w->index_time[i] = label(summary, x, 154, 125, "", GRAY);
    }
}

static void market_indicator(void)
{
    uint32_t elapsed = lv_tick_elaps(u->market_page_tick);
    u->marker_fading = elapsed < 1200;
    for (int i = 0; i < 2; ++i) {
        bool active = i == (int)u->heat_page;
        int full = active ? 245 : 151, idle = active ? 132 : 72;
        int opacity = elapsed < 400 ? full : elapsed >= 1200 ? idle : full - (int)(elapsed - 400) * (full - idle) / 800;
        lv_obj_t *dot = u->w.market_marker[i];
        if (lv_obj_get_style_bg_opa(dot, 0) != opacity) lv_obj_set_style_bg_opa(dot, (lv_opa_t)opacity, 0);
    }
}

static void heat_page(void)
{
    widgets_t *w = &u->w;
    label(w->body, 4, 4, 140, "成交额前九", D_FG);
    w->quote_date = caption(w->body, 144, 8, WIDTH - 148, "", D_MUTED);
    lv_obj_set_style_text_align(w->quote_date, LV_TEXT_ALIGN_RIGHT, 0);
    for (int i = 0; i < DASH_SECTOR_MAX; ++i) {
        int x = D_HEAT_LEFT + (i % 3) * (D_HEAT_TILE_W + D_HEAT_GAP);
        int y = D_HEAT_TOP + (i / 3) * (D_HEAT_TILE_H + D_HEAT_GAP);
        lv_obj_t *tile = w->heat_tiles[i] = box(w->body, x, y, D_HEAT_TILE_W, D_HEAT_TILE_H, D_SURFACE_ALT, A_SECTOR + i);
        lv_obj_set_style_radius(tile, 12, 0);
        lv_obj_set_style_outline_color(tile, lv_color_hex(D_AMBER), 0);
        lv_obj_set_style_outline_pad(tile, 0, 0);
        w->heat_names[i] = label(tile, 10, 8, D_HEAT_TILE_W - 20, "", D_FG);
        lv_label_set_long_mode(w->heat_names[i], LV_LABEL_LONG_MODE_DOTS);
        w->heat_changes[i] = label(tile, 10, 38, D_HEAT_TILE_W - 20, "", D_FG);
        numeric(w->heat_changes[i], NUMBER);
    }
    w->heat_info = caption(w->body, 4, D_HEAT_INFO_Y, WIDTH - 8, "", D_MUTED);
    lv_label_set_long_mode(w->heat_info, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    w->heat_empty = label(w->body, 0, 128, WIDTH, "", D_MUTED);
    lv_obj_set_style_text_align(w->heat_empty, LV_TEXT_ALIGN_CENTER, 0);
    w->heat_retry = button(w->body, (WIDTH - 148) / 2, 173, 148, 48, "重新获取", A_REFRESH, true);
}

static void market_page(void)
{
    widgets_t *w = &u->w;
    for (int i = 0; i < 2; ++i) {
        bool active = i == (int)u->heat_page;
        int h = active ? D_PAGE_PILL_H : D_PAGE_DOT_SIZE;
        int y = D_PAGE_DOT_Y + i * D_PAGE_DOT_GAP + (D_PAGE_PILL_H - h) / 2;
        w->market_marker[i] = box(u->frame, D_PAGE_DOT_X, y, D_PAGE_DOT_SIZE, h,
                                  active ? (i ? D_AMBER : D_CYAN) : D_MUTED, A_NONE);
    }
    market_indicator();
    if (u->heat_page) { heat_page(); return; }

    const unsigned accents[] = {D_CYAN, D_VIOLET, D_AMBER};
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *card = box(w->body, i * (D_INDEX_W + D_INDEX_GAP), 0, D_INDEX_W, D_INDEX_H, D_SURFACE_ALT, A_INDEX + i);
        lv_obj_set_style_radius(card, 12, 0);
        box(card, D_INDEX_W - 31, 12, 22, 3, accents[i], A_NONE);
        label(card, 8, 3, D_INDEX_W - 16, dash_indices[i].name, D_FG);
        w->index_px[i] = label(card, 8, 26, D_INDEX_W - 16, "", D_FG);
        numeric(w->index_px[i], NUMBER);
        w->index_pct[i] = caption(card, 8, 53, D_INDEX_W - 16, "", D_MUTED);
        w->index_time[i] = caption(card, 8, 73, D_INDEX_W - 16, "", D_MUTED);
    }
    mount_chart(&dash_indices[0], D_CHART_Y);
    lv_obj_t *summary = box(w->body, 0, D_BREADTH_Y, WIDTH, D_BREADTH_H, D_SURFACE_ALT, A_NAV + PAGE_WATCH);
    caption(summary, 12, 3, 95, "自选涨跌", D_FG);
    w->breadth = caption(summary, 114, 3, WIDTH - 126, "", D_MUTED);
    lv_obj_set_style_text_align(w->breadth, LV_TEXT_ALIGN_RIGHT, 0);
    box(summary, 178, 33, WIDTH - 190, 5, D_RULE, A_NONE);
    for (int i = 0; i < 3; ++i) {
        w->breadth_count[i] = caption(summary, 12 + i * 52, 26, 52, "", D_MUTED);
        w->breadth_bar[i] = box(summary, 178, 33, 1, 5, D_RULE, A_NONE);
        lv_obj_set_style_radius(w->breadth_bar[i], 0, 0);
    }
}

static lv_obj_t *list_row(lv_obj_t *parent, unsigned slot, int top, int height, int action)
{
    lv_obj_t *row = box(parent, 0, top + (int)slot * LIST_ROW_STEP, WIDTH, height, BG, action);
    if (slot) box(row, 0, 0, WIDTH, 1, D_RULE, A_NONE);
    return row;
}

static lv_obj_t *list_chip(lv_align_t align, int y, unsigned bg, int radius, const char *name, unsigned color, int action)
{
    lv_obj_t *chip = box(u->w.body, 0, y, LV_SIZE_CONTENT, 30, bg, action);
    lv_obj_set_style_radius(chip, radius, 0);
    lv_obj_set_style_border_width(chip, 1, 0);
    lv_obj_set_style_border_color(chip, lv_color_hex(D_RULE), 0);
    lv_obj_set_style_pad_hor(chip, 10, 0);
    lv_obj_set_ext_click_area(chip, 5);
    lv_obj_align(chip, align, 0, y);
    return caption(chip, 0, 3, LV_SIZE_CONTENT, name, color);
}

static watch_sort_t watch_order(void)
{
    if (u->watch_sort != WATCH_DEFAULT) return u->watch_sort;
    return u->cfg.sort_by_change ? WATCH_DESC : WATCH_MANUAL;
}

static const char *watch_sort_label(void)
{
    switch (watch_order()) {
    case WATCH_DESC: return "涨幅 ↓";
    case WATCH_ASC: return "涨幅 ↑";
    default: return "手动顺序";
    }
}

/* Reserve surviving symbols first, so new members cannot take their observations
 * when a phone replaces or reorders a full watchlist. */
static void bind_watch_histories(void)
{
    bool used[DASH_WATCH_MAX] = {false};
    memset(u->w.watch_history, 0, sizeof(u->w.watch_history));
    for (int i = 0; i < u->cfg.count; ++i) {
        for (int j = 0; j < DASH_WATCH_MAX; ++j) {
            if (!strcmp(u->cfg.watch[i].symbol, u->history[j].symbol)) {
                u->w.watch_history[i] = &u->history[j];
                used[j] = true;
                break;
            }
        }
    }
    int i = 0;
    for (int j = 0; j < DASH_WATCH_MAX; ++j) {
        if (used[j]) continue;
        watch_history_t *h = &u->history[j];
        h->data.count = h->preloaded = 0;
        h->checked = false;
        h->symbol[0] = 0;
        while (i < u->cfg.count && u->w.watch_history[i]) ++i;
        if (i < u->cfg.count) {
            memcpy(h->symbol, u->cfg.watch[i].symbol, sizeof(h->symbol));
            u->w.watch_history[i++] = h;
        }
    }
}

static void watch_page(void)
{
    widgets_t *w = &u->w;
    bind_watch_histories();
    w->title = label(w->body, 0, 8, 90, "自选", D_FG);
    lv_obj_set_style_text_font(w->title, &dash_watch_title_font, 0);
    lv_obj_set_height(w->title, LV_SIZE_CONTENT);
    if (u->cfg.count) {
        w->watch_sort_lbl = list_chip(LV_ALIGN_TOP_RIGHT, 7, BG, 15, watch_sort_label(), D_MUTED, A_WATCH_SORT);
        return;
    }
    u->scroll[PAGE_WATCH] = 0;
    u->anchor[0] = 0;
    lv_obj_t *icon = box(w->body, (WIDTH - 38) / 2, 78, 38, 38, BG, A_NONE);
    lv_obj_set_style_radius(icon, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(icon, 2, 0);
    lv_obj_set_style_border_color(icon, lv_color_hex(D_MUTED), 0);
    box(icon, 9, 16, 16, 2, D_MUTED, A_NONE);
    box(icon, 16, 9, 2, 16, D_MUTED, A_NONE);
    lv_obj_t *heading = label(w->body, 0, 135, WIDTH, "还没有自选", D_FG);
    lv_obj_set_style_text_align(heading, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *hint = caption(w->body, 0, 173, WIDTH, "手机连接同一 Wi-Fi，扫码打开管理页", D_MUTED);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *add = box(w->body, (WIDTH - 190) / 2, 216, 190, 44, D_FG, A_PAIR);
    lv_obj_set_style_radius(add, 22, 0);
    lv_obj_t *title = label(add, 0, 8, 190, "用手机添加证券", BG);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
}

enum { WATCH_PRICE_W = 110, WATCH_SPARK_X = WIDTH - WATCH_PRICE_W - 12 - WATCH_SPARK_W };

static void create_row(row_t *r, unsigned slot)
{
    r->box = list_row(u->w.body, slot, WATCH_LIST_Y, LIST_ROW_STEP, A_STOCK + (int)slot);
    r->name = label(r->box, 0, 6, WIDTH - WATCH_PRICE_W - 12, "", D_FG);
    lv_label_set_long_mode(r->name, LV_LABEL_LONG_MODE_DOTS);
    r->code = caption(r->box, 0, 35, WATCH_SPARK_X - 12, "", D_MUTED);
    r->price = label(r->box, WIDTH - WATCH_PRICE_W, 5, WATCH_PRICE_W, "", D_FG);
    numeric(r->price, NUMBER);
    lv_obj_set_style_text_align(r->price, LV_TEXT_ALIGN_RIGHT, 0);
    r->pct = caption(r->box, WIDTH - WATCH_PRICE_W, 35, WATCH_PRICE_W, "", D_MUTED);
    lv_obj_set_style_text_align(r->pct, LV_TEXT_ALIGN_RIGHT, 0);
}

static int64_t watch_source_day(time_t t) { return ((int64_t)t + 8 * 3600) / 86400; }

static bool append_watch_point(watch_history_t *h, dash_spark_point_t point)
{
    dash_watch_spark_t *s = &h->data;
    if (point.asof <= 0 || !isfinite(point.price) || point.price <= 0) return false;
    if (s->count) {
        dash_spark_point_t *last = &s->points[s->count - 1];
        if (point.asof < last->asof) {
            if (!h->preloaded || s->count == DASH_SPARK_POINTS || watch_source_day(point.asof) != watch_source_day(last->asof))
                return false;
            int at = 0;
            while (at < h->preloaded && s->points[at].asof < point.asof) ++at;
            if (at == h->preloaded || s->points[at].asof == point.asof) return false;
            memmove(s->points + at + 1, s->points + at, (s->count - at) * sizeof(s->points[0]));
            s->points[at] = point;
            ++s->count;
            ++h->preloaded;
            return true;
        }
        if (watch_source_day(point.asof) != watch_source_day(last->asof)) s->count = h->preloaded = 0;
        else if (point.asof == last->asof) {
            if (point.price == last->price) return false;
            last->price = point.price;
            return true;
        } else if (point.price == last->price && (last->asof + 8 * 3600) % 86400 >= 15 * 3600) {
            return false; /* Sources can timestamp the same closing price again after 15:00. */
        }
    }
    if (s->count == DASH_SPARK_POINTS) {
        int drop = 0; /* With quotes alone, keep the latest 20 observations. */
        if (h->preloaded) {
            /* Keep the minute feed's endpoints. Discard the least significant interior
             * vertex of the combined path, so later swings can still enter a full curve. */
            drop = h->preloaded == s->count ? 1 : s->count - 1;
            double smallest = INFINITY;
            for (int i = s->count - 1; i > 0; --i) {
                if (i == h->preloaded - 1) continue;
                const dash_spark_point_t *prev = &s->points[i - 1], *p = &s->points[i];
                const dash_spark_point_t *next = i + 1 < s->count ? &s->points[i + 1] : &point;
                double area = fabs((p->price - prev->price) * (next->asof - prev->asof) -
                                   (next->price - prev->price) * (p->asof - prev->asof));
                if (area < smallest) { smallest = area; drop = i; }
            }
            if (drop < h->preloaded) --h->preloaded;
        }
        --s->count;
        memmove(s->points + drop, s->points + drop + 1, (s->count - drop) * sizeof(s->points[0]));
    }
    s->points[s->count++] = point;
    return true;
}

static bool preload_watch_history(watch_history_t *h, const quote_t *q)
{
    dash_watch_spark_t batch;
    if (!dash_watch_spark_get(h->symbol, &batch) || !batch.count || batch.count > DASH_SPARK_POINTS) return false;
    time_t end = batch.points[batch.count - 1].asof;
    int64_t day = watch_source_day(end);
    if ((h->data.count && watch_source_day(h->data.points[h->data.count - 1].asof) > day) ||
        (h->preloaded && h->data.points[h->preloaded - 1].asof > end)) return false;
    for (int i = 0; i < batch.count; ++i) {
        const dash_spark_point_t *p = &batch.points[i];
        if (p->asof <= 0 || watch_source_day(p->asof) != day || (i && p->asof <= batch.points[i - 1].asof) ||
            !isfinite(p->price) || p->price <= 0) return false;
    }
    dash_watch_spark_t previous = h->data;
    int first_observed = h->preloaded;
    h->data = batch;
    h->preloaded = batch.count;
    for (int i = first_observed; i < previous.count; ++i) append_watch_point(h, previous.points[i]);
    if (q) append_watch_point(h, (dash_spark_point_t){q->asof, q->price});
    for (int i = first_observed - 1; i >= 0 && h->data.count < DASH_SPARK_POINTS; --i) {
        if (previous.points[i].asof < end) append_watch_point(h, previous.points[i]);
    }
    return previous.count != h->data.count || memcmp(previous.points, h->data.points, h->data.count * sizeof(batch.points[0]));
}

static void watch_spark(row_t *r, watch_history_t *h, const quote_t *q, bool changed)
{
    const dash_watch_spark_t *s = &h->data;
    bool show = s->count >= 2;
    int name_width = (show ? WATCH_SPARK_X : WIDTH - WATCH_PRICE_W) - 12;
    if (lv_obj_get_style_width(r->name, 0) != name_width) lv_obj_set_width(r->name, name_width);
    if (!show) { visible(r->spark, false); return; }
    if (!r->spark) {
        r->spark = lv_line_create(r->box);
        lv_obj_remove_style_all(r->spark);
        lv_obj_set_pos(r->spark, WATCH_SPARK_X, (LIST_ROW_STEP - WATCH_SPARK_H) / 2);
        lv_obj_set_size(r->spark, WATCH_SPARK_W, WATCH_SPARK_H);
        lv_obj_set_style_line_width(r->spark, 2, 0);
        lv_obj_set_style_line_rounded(r->spark, true, 0);
    }
    const dash_spark_point_t *last = &s->points[s->count - 1];
    if (changed) {
        double low = s->points[0].price, high = low;
        for (int i = 1; i < s->count; ++i) { low = fmin(low, s->points[i].price); high = fmax(high, s->points[i].price); }
        time_t first = s->points[0].asof, span = last->asof - first;
        for (int i = 0; i < s->count; ++i) {
            h->points[i].x = 1 + (int)((s->points[i].asof - first) * (WATCH_SPARK_W - 3) / span);
            h->points[i].y = high == low ? WATCH_SPARK_H / 2 : WATCH_SPARK_H - 3 -
                (int)lround((s->points[i].price - low) / (high - low) * (WATCH_SPARK_H - 6));
        }
    }
    if (changed || lv_line_get_points(r->spark) != h->points || lv_line_get_point_count(r->spark) != s->count)
        lv_line_set_points(r->spark, h->points, s->count);
    unsigned color = q && watch_source_day(q->asof) == watch_source_day(last->asof) && isfinite(q->previous) && q->previous > 0 ?
                     change_color(last->price - q->previous) : D_MUTED;
    lv_color_t stroke = lv_color_hex(color);
    if (!lv_color_eq(lv_obj_get_style_line_color(r->spark, 0), stroke)) lv_obj_set_style_line_color(r->spark, stroke, 0);
    visible(r->spark, true);
}

static void watch_viewport(void)
{
    widgets_t *w = &u->w;
    char symbols[DASH_SPARK_VISIBLE][sizeof(u->watch_view[0])] = {0};
    int first = 0, count = 0;
    if (u->awake && u->page == PAGE_WATCH && !u->menu && w->row_count) {
        int top = lv_obj_get_scroll_y(w->body) - WATCH_LIST_Y;
        int bottom = top + lv_obj_get_content_height(w->body);
        first = LV_MAX(0, top) / LIST_ROW_STEP;
        int end = LV_MIN((int)w->row_count, (bottom + LIST_ROW_STEP - 1) / LIST_ROW_STEP);
        for (int slot = first; slot < end && count < DASH_SPARK_VISIBLE; ++slot)
            memcpy(symbols[count++], w->rows[slot].security.symbol, sizeof(symbols[0]));
    }
    bool moved = (size_t)count != u->watch_view_count || memcmp(symbols, u->watch_view, count * sizeof(symbols[0]));
    if (moved) {
        memcpy(u->watch_view, symbols, count * sizeof(symbols[0]));
        u->watch_view_count = count;
        dash_watch_spark_view(count ? u->watch_view : NULL, count);
    }
    if (!count) return;
    uint32_t gen = dash_watch_spark_generation();
    if (!moved && gen == w->watch_spark_gen) return;
    w->watch_spark_gen = gen;
    for (int j = first; j < first + count; ++j) {
        int i = u->order[j];
        watch_history_t *h = w->watch_history[i];
        if (h->checked && h->checked_gen == gen) continue;
        h->checked = true;
        h->checked_gen = gen;
        const quote_t *q = u->watch_valid[i] ? &u->watch_q[i] : NULL;
        if (preload_watch_history(h, q)) watch_spark(&w->rows[j], h, q, true);
    }
}

static void watch_update(time_t now)
{
    widgets_t *w = &u->w;
    int count = u->cfg.count;
    if (!count) { watch_viewport(); return; }
    uint64_t gen = dash_quotes_generation();
    int64_t day = watch_source_day(now);
    bool read_quotes = !w->row_count || gen != w->watch_quote_gen || u->cfg.revision != w->watch_config_rev;
    if (!read_quotes && !u->scroll_restore && day == w->watch_day && u->net.online == w->watch_online) {
        watch_viewport();
        return;
    }
    w->watch_config_rev = u->cfg.revision;
    w->watch_quote_gen = gen;
    w->watch_day = day;
    w->watch_online = u->net.online;
    if (!u->scroll_restore) remember_scroll();
    watch_sort_t sort = watch_order();
    for (int i = 0; i < count; i++) {
        if (read_quotes) u->watch_valid[i] = dash_quote_get(u->cfg.watch[i].symbol, &u->watch_q[i]);
        int j = i;
        double pct = u->watch_valid[i] ? change(&u->watch_q[i]) : NAN;
        while (sort != WATCH_MANUAL && isfinite(pct) && j > 0) {
            int prev = u->order[j - 1];
            double other = u->watch_valid[prev] ? change(&u->watch_q[prev]) : NAN;
            if (isfinite(other) && (sort == WATCH_DESC ? other >= pct : other <= pct)) break;
            u->order[j] = prev;
            --j;
        }
        u->order[j] = i;
    }
    int target = u->scroll[PAGE_WATCH];
    for (int j = 0; j < count; j++) {
        int i = u->order[j];
        row_t *r = &w->rows[j];
        if (!r->box) create_row(r, j);
        const security_t *s = &u->cfg.watch[i];
        const quote_t *q = u->watch_valid[i] ? &u->watch_q[i] : NULL;
        text(r->name, s->name);
        r->security = *s;
        char id[16];
        display_symbol(s, id);
        if (!q) print(r->code, "%s · 暂无报价", id);
        else if (!u->net.online || watch_source_day(q->asof) != day) {
            char asof[24];
            stamp(asof, sizeof(asof), q->asof, "%m-%d %H:%M");
            print(r->code, "%s · %s", id, asof);
        } else text(r->code, id);
        double pct = change(q);
        unsigned color = change_color(pct);
        price(r->price, q ? q->price : NAN, precision(s));
        ink(r->price, color);
        percent(r->pct, pct);
        watch_history_t *h = w->watch_history[i];
        bool changed = q && append_watch_point(h, (dash_spark_point_t){q->asof, q->price});
        watch_spark(r, h, q, changed);
        if (!strcmp(s->symbol, u->anchor)) target = WATCH_LIST_Y + j * LIST_ROW_STEP + u->anchor_offset;
    }
    for (unsigned j = (unsigned)count; j < w->row_count; ++j) {
        lv_obj_delete(w->rows[j].box);
        w->rows[j] = (row_t){0};
    }
    w->row_count = count;
    lv_obj_update_layout(w->body);
    int y = lv_obj_get_scroll_y(w->body);
    target = LV_CLAMP(0, target, LV_MAX(0, y + lv_obj_get_scroll_bottom(w->body)));
    if (y != target) lv_obj_scroll_to_y(w->body, target, LV_ANIM_OFF);
    u->scroll_restore = false;
    watch_viewport();
}

static void portfolio_page(void)
{
    widgets_t *w = &u->w;
    u->pf_dirty = true;
    u->pf_waiting = false;
    if (!u->pf.count) {
        lv_obj_t *empty = label(w->body, 0, 74, WIDTH, "暂无持仓记录", D_FG);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_t *hint = caption(w->body, 20, 114, WIDTH - 40, "手机连同一 Wi-Fi 打开看板地址录入持仓", D_MUTED);
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
        button(w->body, (WIDTH - 248) / 2, 162, 248, 50, "查看手机管理地址", A_PAIR, true);
        return;
    }
    w->pf_hero = box(w->body, 0, 0, WIDTH, 112, D_SURFACE, A_NONE);
    lv_obj_set_style_radius(w->pf_hero, 12, 0);
    w->pf_title = caption(w->pf_hero, 12, 7, 300, "持仓总市值", D_MUTED);
    w->pf_priv_btn = box(w->pf_hero, WIDTH - 78, 5, 66, 26, D_SURFACE_ALT, A_PF_PRIV);
    lv_obj_set_style_radius(w->pf_priv_btn, 13, 0);
    lv_obj_set_style_border_width(w->pf_priv_btn, 1, 0);
    lv_obj_set_style_border_color(w->pf_priv_btn, lv_color_hex(D_RULE), 0);
    w->pf_priv_lbl = caption(w->pf_priv_btn, 0, 2, 64, "隐藏", D_MUTED);
    lv_obj_set_style_text_align(w->pf_priv_lbl, LV_TEXT_ALIGN_CENTER, 0);
    w->pf_mv = label(w->pf_hero, 12, 31, 208, "", D_FG);
    numeric(w->pf_mv, HERO_NUM);
    w->pf_day_val = caption(w->pf_hero, 220, 38, WIDTH - 232, "", D_MUTED);
    lv_obj_set_style_text_align(w->pf_day_val, LV_TEXT_ALIGN_RIGHT, 0);
    box(w->pf_hero, 12, 68, WIDTH - 24, 1, D_RULE, A_NONE);
    w->pf_pnl_val = caption(w->pf_hero, 12, 74, 248, "", D_MUTED);
    w->pf_meta = caption(w->pf_hero, 260, 74, WIDTH - 272, "", D_MUTED);
    lv_obj_set_style_text_align(w->pf_meta, LV_TEXT_ALIGN_RIGHT, 0);
    w->pf_alloc_bg = box(w->pf_hero, 12, 101, WIDTH - 24, 4, D_RULE, A_NONE);
    lv_obj_set_style_radius(w->pf_alloc_bg, 2, 0);

    w->pf_sort_lbl = list_chip(LV_ALIGN_TOP_LEFT, 119, D_SURFACE_ALT, 8, pf_sort_names[u->pf.sort_mode], D_AMBER, A_PF_SORT);
    w->pf_col_lbl = list_chip(LV_ALIGN_TOP_RIGHT, 119, D_SURFACE_ALT, 8, pf_col_names[u->pf.col_mode], D_BLUE, A_PF_COL);
}

static void create_pos_row(pos_row_t *r, unsigned slot)
{
    r->box = list_row(u->w.body, slot, PF_LIST_Y, PF_ROW_H, A_POS + (int)slot);
    r->name = label(r->box, 0, 4, 170, "", D_FG);
    lv_label_set_long_mode(r->name, LV_LABEL_LONG_MODE_DOTS);
    r->est = caption(r->box, 146, 7, 24, "估", D_AMBER);
    lv_obj_set_style_bg_color(r->est, lv_color_hex(EST_BG), 0);
    lv_obj_set_style_bg_opa(r->est, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(r->est, 4, 0);
    lv_obj_set_style_text_align(r->est, LV_TEXT_ALIGN_CENTER, 0);
    visible(r->est, false);
    r->sub = caption(r->box, 0, 33, 181, "", D_MUTED);
    lv_label_set_long_mode(r->sub, LV_LABEL_LONG_MODE_DOTS);
    r->price = label(r->box, 184, 4, 106, "", D_FG);
    lv_obj_set_style_text_align(r->price, LV_TEXT_ALIGN_RIGHT, 0);
    r->cost = caption(r->box, 184, 33, 106, "", D_MUTED);
    lv_obj_set_style_text_align(r->cost, LV_TEXT_ALIGN_RIGHT, 0);
    r->v1 = label(r->box, 298, 4, WIDTH - 298, "", D_FG);
    lv_obj_set_style_text_align(r->v1, LV_TEXT_ALIGN_RIGHT, 0);
    r->v2 = caption(r->box, 298, 33, WIDTH - 298, "", D_MUTED);
    lv_obj_set_style_text_align(r->v2, LV_TEXT_ALIGN_RIGHT, 0);
}

static double portfolio_sort_key(int i, const double *mv, const double *pnl_pct, const double *day_pnl)
{
    switch (u->pf.sort_mode) {
    case PF_SORT_MV: return isfinite(mv[i]) ? mv[i] : -1e30;
    case PF_SORT_PNL: return isfinite(pnl_pct[i]) ? pnl_pct[i] : -1e30;
    case PF_SORT_DAY: return isfinite(day_pnl[i]) ? day_pnl[i] : -1e30;
    default: return (double)(-i);
    }
}

static void portfolio_update(time_t now)
{
    widgets_t *w = &u->w;
    int count = u->pf.count;
    if (!count || !w->pf_hero) return;
    /* O(1) idle fast-path: skip mutex loops, formatting and layout when nothing changed. */
    uint64_t qgen = dash_quotes_generation();
    const char *stage = dash_market_stage(now);
    bool preopen = !strcmp(stage, "开市前");
    /* On a known trading day, suspended/offline holdings can all have yesterday's close.
     * On a closure or without a trusted clock/calendar, use the latest source trading date. */
    bool trading_day = now >= 1577836800 && strcmp(stage, "休市") && strcmp(stage, "日历待更新") && strcmp(stage, "待校时");
    int64_t session_day = trading_day ? (now + 28800) / 86400 : 0;
    if (!u->pf_dirty && !u->scroll_restore && qgen == u->pf_quote_gen &&
        session_day == u->pf_session_day && preopen == u->pf_preopen) return;
    u->pf_dirty = false;
    u->pf_quote_gen = qgen;
    u->pf_session_day = session_day;
    u->pf_preopen = preopen;

    if (!u->scroll_restore) remember_scroll();
    time_t newest_asof = 0;
    for (int i = 0; i < count; ++i) {
        u->pf_valid[i] = dash_quote_get(u->pf.items[i].security.symbol, &u->pf_q[i]) &&
                         isfinite(u->pf_q[i].price) && u->pf_q[i].price > 0;
        if (u->pf_valid[i] && u->pf_q[i].asof > newest_asof) newest_asof = u->pf_q[i].asof;
    }
    int64_t valuation_day = session_day ? session_day : (newest_asof + 28800) / 86400;

    double mv[DASH_POS_MAX], pnl[DASH_POS_MAX], pnl_pct[DASH_POS_MAX], day_pnl[DASH_POS_MAX], day_pct[DASH_POS_MAX];
    bool day_ok[DASH_POS_MAX], is_est[DASH_POS_MAX];
    double total_mv = 0, total_pnl = 0, total_cost_pos = 0, total_day_pnl = 0, total_prev_base = 0;
    int valid_count = 0, day_valid_count = 0, stale_count = 0;
    bool any_est = false;
    for (int i = 0; i < count; ++i) {
        const position_t *it = &u->pf.items[i];
        double cost = (double)it->cost_milli / (double)DASH_COST_SCALE;
        double shares = (double)it->shares;
        mv[i] = pnl[i] = pnl_pct[i] = day_pnl[i] = day_pct[i] = NAN;
        day_ok[i] = false;
        is_est[i] = !preopen && it->updated_at > 0 &&
                    ((it->updated_at + 28800) / 86400) == valuation_day &&
                    ((it->updated_at + 28800) % 86400) >= (9 * 3600 + 15 * 60);
        if (is_est[i]) any_est = true;
        if (u->pf_valid[i]) {
            const quote_t *q = &u->pf_q[i];
            mv[i] = q->price * shares;
            pnl[i] = (q->price - cost) * shares;
            if (cost > 0) pnl_pct[i] = (q->price - cost) * 100.0 / cost;
            ++valid_count;
            total_mv += mv[i];
            total_pnl += pnl[i];
            if (cost > 0) total_cost_pos += cost * shares;
            int64_t qday = (q->asof + 28800) / 86400;
            if (preopen || qday != valuation_day) {
                day_pnl[i] = 0;
                ++stale_count;
            } else if (isfinite(q->previous) && q->previous > 0) {
                day_ok[i] = true;
                day_pnl[i] = (q->price - q->previous) * shares;
                day_pct[i] = (q->price - q->previous) * 100.0 / q->previous;
                total_day_pnl += day_pnl[i];
                total_prev_base += q->previous * shares;
                ++day_valid_count;
            }
        }
    }

    for (int i = 0; i < count; ++i) {
        int j = i;
        double key = portfolio_sort_key(i, mv, pnl_pct, day_pnl);
        while (u->pf.sort_mode != PF_SORT_MANUAL && j > 0) {
            int prev = u->pf_order[j - 1];
            double other = portfolio_sort_key(prev, mv, pnl_pct, day_pnl);
            if (other >= key) break;
            u->pf_order[j] = prev;
            --j;
        }
        u->pf_order[j] = (uint8_t)i;
    }

    u->pf_no_quotes = valid_count == 0;
    bool priv = u->pf.privacy_mask;
    double cash = (double)u->pf.cash_cent / 100.0;
    double total_asset = total_mv + cash;
    if (cash > 0 && valid_count) print(w->pf_title, "持仓总市值 · 仓位 %.1f%%", total_mv * 100.0 / total_asset);
    else text(w->pf_title, cash > 0 ? "持仓总市值 · 仓位 —" : "持仓总市值");
    text(w->pf_priv_lbl, priv ? "显示" : "隐藏");
    ink(w->pf_priv_lbl, priv ? D_BLUE : D_MUTED);
    lv_color_t border_c = lv_color_hex(priv ? D_BLUE : D_RULE);
    if (!lv_color_eq(lv_obj_get_style_border_color(w->pf_priv_btn, 0), border_c))
        lv_obj_set_style_border_color(w->pf_priv_btn, border_c, 0);

    portfolio_value(w->pf_mv, valid_count ? total_mv : NAN, priv);

    double day_base = total_prev_base + cash;
    if (day_valid_count || (valid_count && stale_count == valid_count)) {
        char dbuf[32];
        if (priv) snprintf(dbuf, sizeof(dbuf), "****");
        else format_compact_money(dbuf, sizeof(dbuf), total_day_pnl, day_valid_count > 0);
        if (day_base > 0) print(w->pf_day_val, "今日 %s %+.2f%%", dbuf, total_day_pnl * 100.0 / day_base);
        else print(w->pf_day_val, "今日 %s —", dbuf);
        ink(w->pf_day_val, change_color(total_day_pnl));
    } else {
        text(w->pf_day_val, priv ? "今日 ****" : "今日 —");
        ink(w->pf_day_val, D_MUTED);
    }

    if (valid_count > 0) {
        char pbuf[32];
        if (priv) snprintf(pbuf, sizeof(pbuf), "****");
        else format_compact_money(pbuf, sizeof(pbuf), total_pnl, true);
        if (total_cost_pos > 0) print(w->pf_pnl_val, "浮盈 %s (%+.2f%%)", pbuf, total_pnl * 100.0 / total_cost_pos);
        else print(w->pf_pnl_val, "浮盈 %s (—)", pbuf);
        ink(w->pf_pnl_val, change_color(total_pnl));
    } else {
        text(w->pf_pnl_val, priv ? "浮盈 ****" : "浮盈 —");
        ink(w->pf_pnl_val, D_MUTED);
    }

    char hm[16];
    stamp(hm, sizeof(hm), newest_asof, "%H:%M");
    print(w->pf_meta, "%d/%d只%s · %s", valid_count, count, any_est ? "·含估" : "", newest_asof ? hm : "待报价");

    int bar_w = WIDTH - 24;
    double acc = 0;
    for (int j = 0; j < count; ++j) {
        if (!u->pf_valid[u->pf_order[j]] || total_mv <= 0) {
            visible(w->pf_alloc[j], false);
            continue;
        }
        int idx = u->pf_order[j];
        int x0 = (int)(acc * bar_w / total_mv);
        acc += mv[idx];
        int x1 = (int)(acc * bar_w / total_mv);
        int seg_w = x1 - x0;
        if (seg_w < 1) seg_w = 1;
        if (x0 + seg_w > bar_w) seg_w = bar_w - x0;
        if (seg_w <= 0) { visible(w->pf_alloc[j], false); continue; }
        if (!w->pf_alloc[j]) {
            w->pf_alloc[j] = box(w->pf_hero, 12, 101, 1, 4, D_RULE, A_NONE);
            lv_obj_set_style_radius(w->pf_alloc[j], 0, 0);
        }
        visible(w->pf_alloc[j], true);
        set_bar_geom(w->pf_alloc[j], 12 + x0, seg_w > 1 && j + 1 < count ? seg_w - 1 : seg_w);
        fill(w->pf_alloc[j], change_color(pnl[idx]));
    }

    text(w->pf_sort_lbl, pf_sort_names[u->pf.sort_mode]);
    text(w->pf_col_lbl, pf_col_names[u->pf.col_mode]);

    int target = u->scroll[PAGE_PORTFOLIO];
    for (int j = 0; j < count; ++j) {
        int i = u->pf_order[j];
        pos_row_t *r = &w->pf_rows[j];
        if (!r->box) create_pos_row(r, (unsigned)j);
        visible(r->box, true);
        const position_t *it = &u->pf.items[i];
        const security_t *s = &it->security;
        const quote_t *q = u->pf_valid[i] ? &u->pf_q[i] : NULL;
        int d = precision(s);
        if (strcmp(r->security.symbol, s->symbol) || strcmp(r->security.name, s->name)) text(r->name, s->name);
        r->security = *s;
        visible(r->est, is_est[i]);
        int nw = is_est[i] ? 138 : 170;
        if (lv_obj_get_width(r->name) != nw) lv_obj_set_width(r->name, nw);

        char id[16];
        display_symbol(s, id);
        if (priv) print(r->sub, "%s · ****", id);
        else print(r->sub, "%s · %lld%s", id, (long long)it->shares, unit_label(s->kind));

        double cost = (double)it->cost_milli / (double)DASH_COST_SCALE;
        if (q) {
            price(r->price, q->price, d);
            ink(r->price, change_color(day_pct[i]));
        } else {
            text(r->price, "—");
            ink(r->price, D_MUTED);
        }
        if (priv) text(r->cost, "本 ****");
        else print(r->cost, "本 %.*f", d, cost);

        if (!q) {
            text(r->v1, priv ? "****" : "—"); ink(r->v1, D_MUTED);
            text(r->v2, "暂无报价"); ink(r->v2, D_MUTED);
        } else if (u->pf.col_mode == PF_COL_PNL) {
            char b1[32];
            if (priv) snprintf(b1, sizeof(b1), "****");
            else format_compact_money(b1, sizeof(b1), pnl[i], true);
            unsigned col = change_color(pnl[i]);
            text(r->v1, b1); ink(r->v1, col);
            if (cost <= 0) { text(r->v2, "负成本"); ink(r->v2, col); }
            else { print(r->v2, "%+.2f%%", pnl_pct[i]); ink(r->v2, col); }
        } else if (u->pf.col_mode == PF_COL_DAY) {
            if (day_ok[i]) {
                char b1[32];
                if (priv) snprintf(b1, sizeof(b1), "****");
                else format_compact_money(b1, sizeof(b1), day_pnl[i], true);
                unsigned col = change_color(day_pnl[i]);
                text(r->v1, b1); ink(r->v1, col);
                print(r->v2, "%+.2f%%", day_pct[i]); ink(r->v2, col);
            } else {
                text(r->v1, priv ? "****" : isfinite(day_pnl[i]) ? "0.00" : "—"); ink(r->v1, D_MUTED);
                text(r->v2, preopen ? "待开盘" : "—"); ink(r->v2, D_MUTED);
            }
        } else {
            char b1[32];
            if (priv) snprintf(b1, sizeof(b1), "****");
            else format_compact_money(b1, sizeof(b1), mv[i], false);
            text(r->v1, b1); ink(r->v1, D_FG);
            double wt = mv[i] * 100.0 / total_asset;
            print(r->v2, "仓 %.1f%%", wt); ink(r->v2, D_MUTED);
        }
        if (u->pf_anchor[0] && !strcmp(s->symbol, u->pf_anchor)) target = PF_LIST_Y + j * LIST_ROW_STEP + u->pf_anchor_offset;
    }
    for (unsigned j = (unsigned)count; j < w->pf_row_count; ++j) {
        lv_obj_delete(w->pf_rows[j].box);
        w->pf_rows[j] = (pos_row_t){0};
        if (w->pf_alloc[j]) { lv_obj_delete(w->pf_alloc[j]); w->pf_alloc[j] = NULL; }
    }
    w->pf_row_count = (unsigned)count;
    lv_obj_update_layout(w->body);
    int scroll_y = lv_obj_get_scroll_y(w->body);
    int max_scroll = LV_MAX(0, scroll_y + lv_obj_get_scroll_bottom(w->body));
    target = LV_CLAMP(0, target, max_scroll);  /* The phone may have removed the visible tail. */
    if (scroll_y != target) lv_obj_scroll_to_y(w->body, target, LV_ANIM_OFF);
    u->scroll_restore = false;
}

static bool portfolio_source_error(const char *status)
{
    return !strcmp(status, "报价暂缺") || !strcmp(status, "上次快照") || !strcmp(status, "报价未更新") ||
           !strcmp(status, "更新延迟") || !strcmp(status, "报价滞后") || !strcmp(status, "部分报价暂缺");
}

static void portfolio_loading(void)
{
    widgets_t *w = &u->w;
    const char *status = dash_data_status();
    /* The worker can still report the preceding page's source until the first request starts. */
    bool waiting = u->pf.count && u->pf_no_quotes && u->net.online && !portfolio_source_error(status) &&
                   strcmp(status, "待校时") && !strstr(status, "休市");
    if (waiting && !u->pf_waiting) u->pf_wait_tick = lv_tick_get();
    u->pf_waiting = waiting;
    bool show = waiting && lv_tick_elaps(u->pf_wait_tick) >= 300;
    if (show && !w->pf_skeleton) {
        lv_obj_t *layer = w->pf_skeleton = box(u->frame, D_BODY_X, D_BODY_Y, WIDTH, lv_obj_get_height(w->body), BG, A_NONE);
        lv_obj_add_flag(layer, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *hero = box(layer, 0, 0, WIDTH, 112, D_SURFACE, A_NONE);
        caption(hero, 12, 9, 300, "正在加载持仓行情", D_MUTED);
        box(hero, 12, 40, 160, 21, D_RULE, A_NONE);
        box(hero, 12, 78, 276, 12, D_RULE, A_NONE);
        for (int i = 0; i < 3; ++i) {
            lv_obj_t *row = list_row(layer, (unsigned)i, PF_LIST_Y, PF_ROW_H, A_NONE);
            box(row, 10, 10, 104, 15, D_RULE, A_NONE);
            box(row, 10, 36, 134, 10, D_RULE, A_NONE);
            box(row, WIDTH - 84, 10, 72, 15, D_RULE, A_NONE);
        }
    }
    visible(w->pf_skeleton, show);
}

static void portfolio_preference(int action)
{
    /* Apply the choice shown to the user, including when a phone edit wins the first CAS. */
    esp_err_t err = ESP_ERR_INVALID_STATE;
    for (int i = 0; i < 3 && err == ESP_ERR_INVALID_STATE; ++i) {
        dash_portfolio_get(&u->pf_fresh);
        u->pf_edit = u->pf_fresh;
        if (action == A_PF_PRIV) u->pf_edit.privacy_mask = !u->pf.privacy_mask;
        else if (action == A_PF_SORT) u->pf_edit.sort_mode = (u->pf.sort_mode + 1) % PF_SORT_COUNT;
        else u->pf_edit.col_mode = (u->pf.col_mode + 1) % PF_COL_COUNT;
        if (u->pf_edit.privacy_mask == u->pf_fresh.privacy_mask &&
            u->pf_edit.sort_mode == u->pf_fresh.sort_mode && u->pf_edit.col_mode == u->pf_fresh.col_mode) {
            err = ESP_OK;
            break;
        }
        err = dash_portfolio_replace(&u->pf_fresh, &u->pf_edit);
    }
    sync_portfolio();
    if (err != ESP_OK) notify("保存失败 · 请重试");
    portfolio_update(time(NULL));
}

static const char *const field_names[] = {"今开", "最高", "最低", "昨收", "成交量", "成交额"};
enum { DEPTH_GAP = 12, DEPTH_W = (WIDTH - DEPTH_GAP) / 2, DEPTH_ROW_H = 30,
       DEPTH_HEADER_H = 34, DEPTH_H = DEPTH_HEADER_H + 5 * DEPTH_ROW_H };

static void detail_position_summary(int y)
{
    widgets_t *w = &u->w;
    static const char *const titles[] = {"持仓", "市值", "浮动盈亏"};
    const int x[] = {0, 148, 281}, widths[] = {144, 129, WIDTH - 281};
    w->holding_summary = box(w->body, 0, y, WIDTH, 66, BG, A_NONE);
    box(w->holding_summary, 0, 0, WIDTH, 1, DETAIL_RULE, A_NONE);
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *title = caption(w->holding_summary, x[i], 3, widths[i], titles[i], DETAIL_MUTED);
        w->holding_value[i] = label(w->holding_summary, x[i], 21, widths[i], "", FG);
        w->holding_note[i] = caption(w->holding_summary, x[i], 45, widths[i], "", DETAIL_MUTED);
        if (i == 2) {
            lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_set_style_text_align(w->holding_value[i], LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_set_style_text_align(w->holding_note[i], LV_TEXT_ALIGN_RIGHT, 0);
        }
    }
}

static void detail_book(int y)
{
    widgets_t *w = &u->w;
    w->book = box(w->body, 0, y, WIDTH, DEPTH_H, BG, A_NONE);
    box(w->book, 0, 0, WIDTH, 1, DETAIL_RULE, A_NONE);
    for (int side = 0; side < 2; ++side) {
        int x = side * (DEPTH_W + DEPTH_GAP);
        unsigned tint = change_color(side == 0 ? -1 : 1);
        caption(w->book, x, 5, 60, side == 0 ? "卖盘" : "买盘", tint);
        lv_obj_t *unit = caption(w->book, x + 63, 5, DEPTH_W - 63,
                                 u->selected.kind == ASSET_ETF ? "数量(份)" : "数量(股)", DETAIL_MUTED);
        lv_obj_set_style_text_align(unit, LV_TEXT_ALIGN_RIGHT, 0);
        for (int row = 0; row < 5; ++row) {
            int i = side * 5 + row, ry = DEPTH_HEADER_H + row * DEPTH_ROW_H;
            w->book_bar[i] = box(w->book, x, ry + 2, 1, DEPTH_ROW_H - 4, tint, A_NONE);
            lv_obj_set_style_bg_opa(w->book_bar[i], LV_OPA_20, 0);
            lv_obj_set_style_radius(w->book_bar[i], 3, 0);
            visible(w->book_bar[i], false);
            lv_obj_t *rank = caption(w->book, x + 4, ry + 3, 32, "", tint);
            print(rank, "%s%d", side == 0 ? "卖" : "买", side == 0 ? 5 - row : row + 1);
            w->book_px[i] = label(w->book, x + 37, ry, 91, "—", DETAIL_MUTED);
            w->book_size[i] = caption(w->book, x + 130, ry + 3, DEPTH_W - 134, "—", DETAIL_MUTED);
            lv_obj_set_style_text_align(w->book_px[i], LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_set_style_text_align(w->book_size[i], LV_TEXT_ALIGN_RIGHT, 0);
        }
    }
    visible(w->book, false);
}

static void detail_times(int y)
{
    widgets_t *w = &u->w;
    w->times = box(w->body, 0, y, WIDTH, 80, BG, A_NONE);
    box(w->times, 0, 0, WIDTH, 1, DETAIL_RULE, A_NONE);
    static const char *const names[] = {"行情时间", "设备更新", "图表更新"};
    lv_obj_t **values[] = {&w->src_time, &w->get_time, &w->chart_time};
    for (int i = 0; i < 3; ++i) {
        int row = 7 + i * 22;
        caption(w->times, 0, row, 80, names[i], DETAIL_MUTED);
        *values[i] = caption(w->times, 82, row, WIDTH - 82, "", DETAIL_MUTED);
        lv_obj_set_style_text_align(*values[i], LV_TEXT_ALIGN_RIGHT, 0);
    }
}

static void detail_page(void)
{
    widgets_t *w = &u->w;
    lv_obj_t *name = label(w->body, 0, 0, WIDTH, u->selected.name, FG);
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_height(name, LV_SIZE_CONTENT);
    lv_obj_update_layout(name);
    int y = lv_obj_get_height(name) - 2;
    w->big = label(w->body, 0, y, 241, "", FG);
    numeric(w->big, BIG);
    w->chg = label(w->body, 243, y + (BIG)->line_height - 31, WIDTH - 243, "", FG);
    lv_obj_set_style_text_align(w->chg, LV_TEXT_ALIGN_RIGHT, 0);
    y += (BIG)->line_height;
    u->detail_position = find_position(u->selected.symbol);
    u->pf_dirty = true;
    if (u->detail_position) {
        detail_position_summary(y);
        y += 68;
    }
    lv_obj_t *strip = box(w->body, 0, y, WIDTH, 38, PERIOD_TRACK, A_NONE);
    for (int i = 0; i < 4; ++i) {
        bool selected = i == (int)u->period;
        lv_obj_t *tab = w->tabs[i] = box(strip, i * 105 + 3, 2, 103, 34, selected ? PERIOD_ACTIVE : PERIOD_TRACK, A_PERIOD + i);
        lv_obj_set_ext_click_area(tab, 3);
        lv_obj_t *title = caption(tab, 0, 6, 103, periods[i], selected ? GOLD : DETAIL_MUTED);
        lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    }
    y += 41;
    mount_chart(&u->selected, y);
    y += UI_CHART_HEIGHT + 7;
    for (int i = 0; i < 6; ++i) {
        int x = i < 4 ? i * 107 : (i - 4) * 214;
        int top = y + (i < 4 ? 0 : 54);
        int width = i < 4 ? 100 : 208;
        caption(w->body, x, top, width, field_names[i], DETAIL_MUTED);
        w->fields[i] = label(w->body, x, top + 20, width, "", FG);
    }
    y += 110;
    if (u->selected.kind == ASSET_STOCK || u->selected.kind == ASSET_ETF) detail_book(y);
    detail_times(y);
}

static void detail_holding(const quote_t *q, double cost, int digits, uint64_t gen)
{
    if (!u->pf_dirty && gen == u->pf_quote_gen) return;
    u->pf_dirty = false;
    u->pf_quote_gen = gen;
    const position_t *pos = u->detail_position;
    lv_obj_t **value = u->w.holding_value, **note = u->w.holding_note;
    bool masked = u->pf.privacy_mask;
    if (masked) {
        text(value[0], "****");
        text(note[0], "成本 ****");
    } else {
        print(value[0], "%lld%s", (long long)pos->shares, unit_label(pos->security.kind));
        print(note[0], "成本 %.*f", digits, cost);
    }
    if (!q || !isfinite(q->price) || q->price <= 0) {
        text(value[1], masked ? "****" : "—");
        text(value[2], masked ? "****" : "—");
        text(note[1], "仓位 —");
        text(note[2], "—");
        ink(value[2], DETAIL_MUTED);
        ink(note[2], DETAIL_MUTED);
        return;
    }
    double mv = q->price * (double)pos->shares;
    double pnl = (q->price - cost) * (double)pos->shares;
    double assets = mv + (double)u->pf.cash_cent / 100.0;
    for (int i = 0; i < u->pf.count; ++i) {
        const position_t *other = &u->pf.items[i];
        quote_t pq;
        if (other != pos && dash_quote_get(other->security.symbol, &pq) && isfinite(pq.price) && pq.price > 0)
            assets += pq.price * (double)other->shares;
    }
    char amount[32] = "****", profit[32] = "****";
    if (!masked) {
        if (mv >= 1e8) compact_amount(amount, sizeof(amount), mv, "");
        else format_compact_money(amount, sizeof(amount), mv, false);
        if (fabs(pnl) >= 1e8) snprintf(profit, sizeof(profit), "%+.2f亿", pnl / 1e8);
        else format_compact_money(profit, sizeof(profit), pnl, true);
    }
    text(value[1], amount);
    text(value[2], profit);
    print(note[1], "仓位 %.1f%%", 100.0 * mv / assets);
    if (cost > 0) print(note[2], "%+.2f%%", (q->price - cost) * 100.0 / cost);
    else text(note[2], "负成本");
    ink(value[2], change_color(pnl));
    ink(note[2], change_color(pnl));
}

static bool valid_depth_level(double px, double size)
{
    return isfinite(px) && px > 0 && isfinite(size) && size > 0;
}

static void detail_update_book(const quote_t *q, const quote_t *old, int digits)
{
    widgets_t *w = &u->w;
    if (!w->book) return;
    double previous = q && isfinite(q->previous) && q->previous > 0 ? q->previous : 0;
    double old_previous = old && isfinite(old->previous) && old->previous > 0 ? old->previous : 0;
    /* A new timestamp or trade need not change any of the ten levels. */
    if (q && old && previous == old_previous &&
        !memcmp(q->bid, old->bid, sizeof(q->bid)) && !memcmp(q->ask, old->ask, sizeof(q->ask)) &&
        !memcmp(q->bid_size, old->bid_size, sizeof(q->bid_size)) && !memcmp(q->ask_size, old->ask_size, sizeof(q->ask_size))) return;
    double peak = 0;
    unsigned active = 0, changed = 0;
    for (int side = 0; q && side < 2; ++side) {
        const double *px = side ? q->bid : q->ask, *qty = side ? q->bid_size : q->ask_size;
        const double *last_px = old ? (side ? old->bid : old->ask) : NULL;
        const double *last_qty = old ? (side ? old->bid_size : old->ask_size) : NULL;
        for (int i = 0; i < 5; ++i) {
            bool valid = valid_depth_level(px[i], qty[i]);
            if (valid) { peak = fmax(peak, qty[i]); ++active; }
            if (old && (valid != valid_depth_level(last_px[i], last_qty[i]) ||
                        (valid && (px[i] != last_px[i] || qty[i] != last_qty[i])))) ++changed;
        }
    }
    bool show = peak > 0;
    bool was_visible = !lv_obj_has_flag(w->book, LV_OBJ_FLAG_HIDDEN);
    if (show != was_visible) {
        visible(w->book, show);
        int y = lv_obj_get_style_y(w->book, 0) + (show ? DEPTH_H + 8 : 0);
        lv_obj_set_y(w->times, y);
        lv_obj_update_layout(w->body);
        lv_obj_readjust_scroll(w->body, LV_ANIM_OFF);
    }
    if (!show) return;
    /* Each price, quantity and resized bar can queue multiple damage rectangles.
     * Cover a busy book first so LVGL absorbs child invalidations into this area
     * instead of exhausting its damage list and repainting all 480 x 480 pixels. */
    if (was_visible && (changed >= 4 || (active >= 4 && (peak != w->book_peak || previous != old_previous))))
        lv_obj_invalidate(w->book);
    w->book_peak = peak;
    for (int side = 0; side < 2; ++side) {
        bool sell = side == 0;
        for (int row = 0; row < 5; ++row) {
            int i = side * 5 + row, level = sell ? 4 - row : row;
            double px = sell ? q->ask[level] : q->bid[level];
            double size = sell ? q->ask_size[level] : q->bid_size[level];
            bool valid = valid_depth_level(px, size);
            double old_px = old ? (sell ? old->ask[level] : old->bid[level]) : NAN;
            double old_size = old ? (sell ? old->ask_size[level] : old->bid_size[level]) : NAN;
            bool old_valid = old && valid_depth_level(old_px, old_size);
            int width = valid ? LV_MAX(3, (int)lround((size / peak) * DEPTH_W)) : 0;
            if (width != w->book_width[i]) {
                visible(w->book_bar[i], valid);
                if (valid) {
                    lv_obj_set_width(w->book_bar[i], width);
                    if (!sell) lv_obj_set_x(w->book_bar[i], WIDTH - width);
                }
                w->book_width[i] = width;
            }
            if (!valid) {
                if (old_valid || !was_visible) {
                    text(w->book_px[i], "—"); text(w->book_size[i], "—");
                    ink(w->book_px[i], DETAIL_MUTED);
                }
                continue;
            }
            if (!old_valid || px != old_px) price(w->book_px[i], px, digits);
            if (!old_valid || px != old_px || previous != old_previous)
                ink(w->book_px[i], previous ? change_color(px - previous) : GRAY);
            if (!old_valid || size != old_size) {
                if (size < 1e6) print(w->book_size[i], "%.0f", size);
                else {
                    char qty[32];
                    compact_amount(qty, sizeof(qty), size, "");
                    text(w->book_size[i], qty);
                }
            }
        }
    }
}

static void detail_quote_values(const quote_t *q, int digits)
{
    widgets_t *w = &u->w;
    price(w->big, q ? q->price : NAN, digits);
    double pct = change(q);
    ink(w->big, change_color(pct));
    if (isfinite(pct)) print(w->chg, "%+.*f  %+.2f%%", digits, q->price - q->previous, pct);
    else text(w->chg, "—");
    ink(w->chg, change_color(pct));
    const double v[] = {q ? q->open : NAN, q ? q->high : NAN, q ? q->low : NAN,
                        q ? q->previous : NAN, q ? q->volume : NAN, q ? q->amount : NAN};
    for (int i = 0; i < 6; i++) {
        char val[48];
        if (i == 5) compact_amount(val, sizeof(val), v[i], "元");
        else if (i == 4 && (u->selected.kind == ASSET_STOCK || u->selected.kind == ASSET_ETF))
            compact_amount(val, sizeof(val), v[i], u->selected.kind == ASSET_STOCK ? "股" : "份");
        else if (i < 4 && isfinite(v[i]) && v[i] > 0) snprintf(val, sizeof(val), "%.*f", digits, v[i]);
        else snprintf(val, sizeof(val), "—");
        text(w->fields[i], val);
        if (i < 3) ink(w->fields[i], q && isfinite(v[i]) && v[i] > 0 && isfinite(q->previous) && q->previous > 0 ?
                         change_color(v[i] - q->previous) : DETAIL_MUTED);
    }
}

static void detail_update(void)
{
    widgets_t *w = &u->w;
    uint64_t gen, prices;
    dash_quote_generations(&gen, &prices);
    int digits = precision(&u->selected);
    bool first = !w->detail_checked, new_fetch = first;
    char date[30];
    if (first || gen != w->detail_quote_gen) {
        quote_t fresh;
        const quote_t *next = dash_quote_get(u->selected.symbol, &fresh) ? &fresh : NULL;
        const quote_t *old = w->detail_has_quote ? &w->detail_quote : NULL;
        bool presence = (next != NULL) != (old != NULL);
        /* The scalar quote values form one consecutive block before the depth arrays. */
        size_t from = offsetof(quote_t, price), n = offsetof(quote_t, bid) - from;
        if (first || presence || (next && memcmp((const char *)next + from, (const char *)old + from, n)))
            detail_quote_values(next, digits);
        detail_update_book(next, old, digits);
        if (first || presence || (next && (next->asof != old->asof || strcmp(next->source, old->source)))) {
            if (next) {
                stamp(date, sizeof(date), next->asof, "%Y-%m-%d %H:%M:%S");
                print(w->src_time, "%s · %s", date, next->source);
            } else text(w->src_time, "暂无报价");
        }
        new_fetch = first || presence || (next && next->fetched != old->fetched);
        if (next) w->detail_quote = fresh;
        w->detail_has_quote = next != NULL;
        w->detail_quote_gen = gen;
        w->detail_checked = true;
    }
    const quote_t *q = w->detail_has_quote ? &w->detail_quote : NULL;
    const char *status = u->net.online ? dash_data_status() : (q ? "离线快照" : "等待联网");
    if (new_fetch || status != w->detail_status) {
        stamp(date, sizeof(date), q ? q->fetched : 0, "%m-%d %H:%M:%S");
        if (!strcmp(status, "腾讯") || !strcmp(status, "新浪")) text(w->get_time, date);
        else print(w->get_time, "%s · %s", date, status);
        w->detail_status = status; /* The market worker publishes static status strings. */
    }
    double cost_line = NAN;
    if (u->detail_position) {
        double cost = (double)u->detail_position->cost_milli / DASH_COST_SCALE;
        detail_holding(q, cost, digits, prices);
        if (!u->pf.privacy_mask) cost_line = cost;
    }
    /* Chart products arrive independently of quote and trade-price revisions. */
    ui_chart_refresh(u->chart, q, u->cfg.green_up, cost_line);
    time_t chart_stamp = ui_chart_fetched(u->chart);
    if (first || w->detail_chart_stamp != chart_stamp) {
        stamp(date, sizeof(date), chart_stamp, "%m-%d %H:%M:%S");
        print(w->chart_time, "%s · 腾讯", date);
        w->detail_chart_stamp = chart_stamp;
    }
}

#define MENU_LABEL(menu, group, name) [menu] = name,
static const char *const menu_names[] = {
    [M_NONE] = "", [M_CONFIRM] = "确认方向", D_SETTINGS(MENU_LABEL)
};
#undef MENU_LABEL
#define MENU_ROW(menu, group, name) {menu, group},
static const struct { menu_t menu; int group; } settings_rows[] = {D_SETTINGS(MENU_ROW)};
#undef MENU_ROW
#define GROUP_LABEL(id, name, accent) [id] = {name, accent},
static const struct { const char *title; unsigned color; } settings_groups[] = {D_GROUPS(GROUP_LABEL)};
#undef GROUP_LABEL
static const int bright_options[] = {12, 35, 65, 85, 100};
static const int sleep_options[] = {30, 60, 120, 300, 600, 0};

static bool mode_allows_menu(menu_t m, orientation_mode_t mode)
{
    if (m == M_EDGE || m == M_CONFIRM) return mode == MODE_FIXED;
    if (m >= M_MAP_TOP && m <= M_MAP_RIGHT) return mode == MODE_EDGE_PAGES;
    return true;
}

static int setting_value(menu_t m, const dash_config_t *cfg)
{
    switch (m) {
    case M_MODE: return cfg->mode;
    case M_EDGE: return cfg->edge;
    case M_MAP_TOP: case M_MAP_LEFT: case M_MAP_RIGHT: return cfg->edge_page[m - M_MAP_TOP];
    case M_SOURCE: return cfg->source_mode;
    case M_REFRESH: return cfg->refresh_sec;
    case M_COLOR: return cfg->green_up;
    case M_BRIGHT: return cfg->brightness;
    case M_SLEEP: return cfg->sleep_sec;
    case M_DIM: return cfg->dim_clock;
    case M_POWER_SAVE: return cfg->power_save;
    case M_SORT: return cfg->sort_by_change;
    default: return 0;
    }
}

static void option_text(char *out, size_t cap, menu_t m, int v)
{
    const char *s = "";
    switch (m) {
    case M_MODE: s = modes[v].name; break;
    case M_EDGE: s = edges[v]; break;
    case M_MAP_TOP: case M_MAP_LEFT: case M_MAP_RIGHT: s = pages[v]; break;
    case M_SOURCE: s = sources[v]; break;
    case M_REFRESH: snprintf(out, cap, "%d 秒", v); return;
    case M_COLOR: s = v ? "绿涨红跌" : "红涨绿跌"; break;
    case M_BRIGHT: snprintf(out, cap, "%d%%", v); return;
    case M_SLEEP: if (v) { snprintf(out, cap, "%d 秒", v); return; } s = "常亮"; break;
    case M_DIM: s = v ? "开启" : "关闭"; break;
    case M_POWER_SAVE: {
        static const char *const names[] = {[POWER_SAVE_AUTO] = "自动（电池供电）", [POWER_SAVE_ON] = "开启", [POWER_SAVE_OFF] = "关闭"};
        s = names[v];
        break;
    }
    case M_SORT: s = v ? "涨幅降序" : "手动顺序"; break;
    default: break;
    }
    snprintf(out, cap, "%s", s);
}

static int option_count(menu_t m)
{
    switch (m) {
    case M_MODE: case M_SOURCE: case M_POWER_SAVE: return 3;
    case M_MAP_TOP: case M_MAP_LEFT: case M_MAP_RIGHT: case M_EDGE: return 4;
    case M_REFRESH: return DASH_REFRESH_COUNT;
    case M_BRIGHT: return 5;
    case M_SLEEP: return 6;
    default: return 2;
    }
}

static int option_value(menu_t m, int i)
{
    if (m == M_REFRESH) return dash_refresh_intervals[i];
    if (m == M_BRIGHT) return bright_options[i];
    if (m == M_SLEEP) return sleep_options[i];
    return i;
}

static void settings_page(void)
{
    widgets_t *w = &u->w;
    int y = 0;
    for (size_t g = 0; g < sizeof(settings_groups) / sizeof(settings_groups[0]); ++g) {
        unsigned accent = settings_groups[g].color;
        box(w->body, 2, y + 9, 3, 13, accent, A_NONE);
        caption(w->body, 14, y + 5, WIDTH - 28, settings_groups[g].title, accent);
        y += D_SETTINGS_HEADER_H;
        lv_obj_t *panel = box(w->body, 0, y, WIDTH, 1, D_SURFACE, A_NONE);
        lv_obj_set_style_radius(panel, 13, 0);
        int height = 0;
        for (size_t i = 0; i < sizeof(settings_rows) / sizeof(settings_rows[0]); ++i) {
            menu_t m = settings_rows[i].menu;
            if (settings_rows[i].group != (int)g || !mode_allows_menu(m, u->cfg.mode)) continue;
            lv_obj_t *row = container(panel, 0, height, WIDTH, D_SETTINGS_ROW_H, m == M_PAIR ? A_PAIR : A_MENU + m);
            label(row, 14, 11, 180, menu_names[m], D_FG);
            char val[48];
            option_text(val, sizeof(val), m, setting_value(m, &u->cfg));
            w->options[m] = label(row, 194, 11, 192, val, D_MUTED);
            lv_obj_set_style_text_align(w->options[m], LV_TEXT_ALIGN_RIGHT, 0);
            label(row, 397, 11, 18, "›", accent);
            if (height) box(row, 14, 0, WIDTH - 28, 1, D_RULE, A_NONE);
            height += D_SETTINGS_ROW_H;
        }
        lv_obj_set_height(panel, height);
        y += height + D_SETTINGS_GROUP_GAP;
    }
    w->netline = label(w->body, 7, y, 412, "", GRAY);
    w->stage = label(w->body, 7, y + 32, 412, "", GRAY);
}

static void pairing_page(void)
{
    widgets_t *w = &u->w;
    bool first = u->menu == M_FIRST_SETUP;
    if (first) {
        label(w->body, 6, 12, 412, "免密码热点", GRAY);
        w->ap = label(w->body, 6, 44, 412, "", FG);
        label(w->body, 6, 102, 412, "管理网址", GRAY);
        w->address = label(w->body, 6, 134, 412, "", FG);
        label(w->body, 184, 218, 228, "配对码", GRAY);
        w->code = label(w->body, 182, 251, 230, "", GOLD);
        numeric(w->code, BIG);
    } else {
        w->netline = label(w->body, 6, 2, 412, "", GOLD);
        w->ap = label(w->body, 6, 32, 412, "", FG);
        w->address = label(w->body, 6, 93, 412, "", FG);
        w->code = label(w->body, 6, 123, 412, "", GOLD);
        label(w->body, 157, 167, 263, "手机浏览器打开上方地址", GRAY);
        label(w->body, 157, 207, 263, "输入配对码管理自选和持仓", GRAY);
        button(w->body, 157, 251, 254, 50, "开启配网热点", A_SETUP, false);
        button(w->body, 6, 316, 405, 49, "返回看板", A_BACK, false);
        label(w->body, 6, 379, WIDTH - 12, "机身按键 · 按键在上时从左到右", FG);
        caption(w->body, 6, 412, WIDTH - 12, "BOOT 返回 / 长按刷新", GRAY);
        caption(w->body, 6, 439, WIDTH - 12, "PWR 息屏或唤醒", GRAY);
        caption(w->body, 6, 466, WIDTH - 12, "KEY 翻页或切周期 / 长按回大盘", GRAY);
    }
#if LV_USE_QRCODE
    w->qr = lv_qrcode_create(w->body);
    lv_qrcode_set_size(w->qr, 142);
    lv_qrcode_set_light_color(w->qr, lv_color_white());
    lv_qrcode_set_dark_color(w->qr, lv_color_black());
    lv_qrcode_set_quiet_zone(w->qr, true);
    lv_obj_set_pos(w->qr, 6, first ? 204 : 161);
    visible(w->qr, false);
#endif
}

static void pairing_update(void)
{
    widgets_t *w = &u->w;
    network_status_t *n = &u->net;
    bool first = u->menu == M_FIRST_SETUP;
    const char *code = n->pairing_code[0] ? n->pairing_code : "—";
    if (first) {
        text(w->ap, n->ap_ssid[0] ? n->ap_ssid : "—");
        text(w->code, code);
    } else {
        if (n->setup_ap) {
            text(w->netline, "配网热点已开启");
            print(w->ap, "免密码热点 %s", n->ap_ssid);
        } else if (n->online) {
            text(w->netline, "已联网 · 手机连接同一局域网");
            text(w->ap, "同一网络内扫码或手动打开地址");
        } else {
            text(w->netline, "等待网络 · 可重新配网");
            text(w->ap, "开启热点后选择 2.4 GHz Wi-Fi");
        }
        print(w->code, "配对码  %s", code);
    }
    char url[64] = "";
    if ((first || n->online || n->setup_ap) && n->address[0] && strcmp(n->address, "0.0.0.0"))
        snprintf(url, sizeof(url), "http://%s/", n->address);
    text(w->address, url[0] ? url : "正在获取本地地址");
#if LV_USE_QRCODE
    if (strcmp(w->qr_value, url)) {
        bool ok = url[0] && lv_qrcode_update(w->qr, url, strlen(url)) == LV_RESULT_OK;
        visible(w->qr, ok);
        if (ok || !url[0]) snprintf(w->qr_value, sizeof(w->qr_value), "%s", url);
    }
#endif
}

static void menu_page(void)
{
    if (u->menu == M_PAIR) { pairing_page(); return; }
    if (u->menu == M_MODE) {
        for (int i = 0; i < option_count(M_MODE); ++i) {
            bool selected = i == (int)u->cfg.mode;
            lv_obj_t *row = box(u->w.body, 0, 110 * i, WIDTH, 100, selected ? SELECT : CARD, A_CHOICE + i);
            label(row, 16, 15, WIDTH - 112, modes[i].name, selected ? GOLD : FG);
            label(row, 16, 55, WIDTH - 32, modes[i].help, GRAY);
            if (selected) {
                lv_obj_t *mark = label(row, WIDTH - 88, 15, 72, "已选", GOLD);
                lv_obj_set_style_text_align(mark, LV_TEXT_ALIGN_RIGHT, 0);
            }
        }
        return;
    }
    if (u->menu == M_TEST) {
        u->w.test_status = label(u->frame, 28, 139, WIDTH, "", GRAY);
        lv_obj_set_style_text_align(u->w.test_status, LV_TEXT_ALIGN_CENTER, 0);
        print(u->w.test_status, "%s · 请点亮色数字 %d", edges[u->edge], u->next_target + 1);
        for (int i = 0; i < 9; i++) {
            char n[] = {(char)('1' + i), 0};
            u->w.target[i] = button(u->frame, 25 + (i % 3) * 188, 54 + (i / 3) * 172,
                                    54, 54, n, A_TARGET + i, i == u->next_target);
        }
        return;
    }
    if (u->menu == M_CONFIRM) {
        print(label(u->w.body, 12, 18, 400, "", FG), "当前预览 · %s", edges[u->edge]);
        u->w.confirm = label(u->w.body, 12, 62, 400, "", GRAY);
        button(u->w.body, 8, 128, 408, 56, "确认并锁定方向", A_CHOICE, true);
        button(u->w.body, 8, 199, 408, 56, "恢复原方向", A_BACK, false);
        return;
    }
    for (int i = 0; i < option_count(u->menu); i++) {
        char s[48];
        int val = option_value(u->menu, i);
        option_text(s, sizeof(s), u->menu, val);
        bool selected = val == setting_value(u->menu, &u->cfg);
        lv_obj_t *row = box(u->w.body, 0, 59 * i, WIDTH, 54, selected ? SELECT : D_SURFACE, A_CHOICE + i);
        label(row, 14, 13, WIDTH - 74, s, selected ? D_AMBER : D_FG);
        if (selected) label(row, WIDTH - 38, 13, 28, "✓", D_AMBER);
    }
}

static bool save_option(menu_t m, int val)
{
    /* Retry only this field against a fresh revision. A phone edit to the
     * watch list or another setting must survive a simultaneous device edit. */
    esp_err_t err = ESP_ERR_INVALID_STATE;
    for (int i = 0; i < 3 && err == ESP_ERR_INVALID_STATE; ++i) {
        dash_config_get(&u->fresh);
        if (!mode_allows_menu(m, u->fresh.mode) ||
            (u->menu == M_CONFIRM && u->fresh.revision != u->cfg.revision)) {
            sync_config();
            return false;
        }
        u->edit = u->fresh;
        switch (m) {
        case M_MODE: u->edit.mode = val; break;
        case M_EDGE: u->edit.edge = val; break;
        case M_MAP_TOP: case M_MAP_LEFT: case M_MAP_RIGHT: u->edit.edge_page[m - M_MAP_TOP] = val; break;
        case M_SOURCE: u->edit.source_mode = val; break;
        case M_REFRESH: u->edit.refresh_sec = val; break;
        case M_COLOR: u->edit.green_up = val; break;
        case M_BRIGHT: u->edit.brightness = val; break;
        case M_SLEEP: u->edit.sleep_sec = val; break;
        case M_DIM: u->edit.dim_clock = val; break;
        case M_POWER_SAVE: u->edit.power_save = val; break;
        case M_SORT: u->edit.sort_by_change = val; break;
        default: return false;
        }
        err = dash_config_replace(&u->fresh, &u->edit);
    }
    if (err != ESP_OK) { notify("保存失败 · 请重试"); return false; }
    dash_config_get(&u->cfg);
    if (u->cfg.mode == MODE_FIXED) {
        u->pending = false;
        if (u->edge != u->cfg.edge) { u->edge = u->cfg.edge; dash_board_orientation(u->edge); }
    }
    return true;
}

static void select_option(int i)
{
    menu_t m = u->menu;
    if (!m || m == M_PAIR || i >= option_count(m)) return;
    int val = option_value(m, i);
    if (m == M_EDGE) {
        sync_config();
        if (u->menu != M_EDGE) return;
        u->preview_from = u->edge;
        u->edge = val;
        u->pending = false;
        dash_board_orientation(u->edge);
        u->preview_tick = lv_tick_get();
        open_menu(M_CONFIRM);
        return;
    }
    if (m == M_CONFIRM) { val = u->edge; m = M_EDGE; }
    if (!save_option(m, val)) return;
    if (m == M_SORT) u->watch_sort = WATCH_DEFAULT;
    u->menu = M_NONE;
    if (m == M_SOURCE || m == M_REFRESH) dash_data_refresh();
    render_page();
    screen_power();
    notify("已保存");
}

static void clock_status(lv_obj_t *line, const char *status)
{
    board_power_t power;
    bool valid = dash_board_power(&power);
    if (valid && power.battery && power.percent >= 0)
        print(line, "%s · %s %d%%", status, power.charging ? "充电中" : "电量", power.percent);
    else print(line, "%s · %s", status, valid && power.usb && !power.battery ? "USB 供电" : "电量待获取");
}

static void heat_update(void)
{
    widgets_t *w = &u->w;
    sector_snapshot_t *snapshot = &u->sectors;
    sector_state_t state = dash_sector_get(snapshot);
    bool have = snapshot->count > 0;
    bool loading = state == SECTOR_WAITING && u->net.online;
    visible(w->heat_empty, !have);
    visible(w->heat_retry, !have && !loading);
    visible(w->heat_info, have);
    if (have) {
        char asof[32];
        stamp(asof, sizeof(asof), snapshot->asof, "%m-%d %H:%M");
        const char *source = state == SECTOR_READY && u->net.online ? "东财" : "东财快照";
        print(w->quote_date, "%s %s", source, asof);
    } else {
        text(w->quote_date, "东方财富");
        text(w->heat_empty, loading ? "正在加载板块行情" : "板块行情暂缺");
    }
    const sector_row_t *selected = NULL;
    for (size_t i = 0; i < DASH_SECTOR_MAX; ++i) {
        lv_obj_t *tile = w->heat_tiles[i];
        visible(tile, have);
        if (!have) continue;
        bool present = i < snapshot->count;
        const sector_row_t *row = &snapshot->rows[i];
        bool focus = present && u->selected_sector[0] && !strcmp(row->code, u->selected_sector);
        if (focus) selected = row;
        if (lv_obj_get_style_outline_width(tile, 0) != (focus ? 2 : 0))
            lv_obj_set_style_outline_width(tile, focus ? 2 : 0, 0);
        fill(tile, D_HEAT_COLOR(row->change_pct, present, !u->cfg.green_up));
        text(w->heat_names[i], present ? row->name : "—");
        if (present && isfinite(row->change_pct)) print(w->heat_changes[i], "%+.2f%%", row->change_pct);
        else text(w->heat_changes[i], "—");
    }
    if (selected) {
        char amount[40];
        compact_amount(amount, sizeof(amount), selected->turnover, "元");
        print(w->heat_info, "%s · %s", selected->name, amount);
    } else {
        u->selected_sector[0] = 0;
        text(w->heat_info, "按成交额排列 · 色深表示涨跌幅度");
    }
}

static void clock_market_update(time_t now)
{
    widgets_t *w = &u->w;
    const char *stage = dash_market_stage(now);
    struct tm tm;
    bool clock_ok = cn_tm(now, &tm);
    bool clock_page_active = u->page == PAGE_CLOCK;
    if (clock_page_active) {
        if (clock_ok) {
            print(w->big, "%02d:%02d", tm.tm_hour, tm.tm_min);
            print(w->date, "%d月%d日", tm.tm_mon + 1, tm.tm_mday);
            print(w->weekday, "星期%s", weekdays[tm.tm_wday]);
            if (u->cfg.dim_clock) {
                int d = (tm.tm_min / 2) % 5;
                lv_obj_set_pos(w->big, CLOCK_X + d, CLOCK_Y + d);
            }
        } else {
            text(w->big, "--:--");
            text(w->date, "北京时间");
            text(w->weekday, "待校时");
        }
        text(w->title, stage);
    }
    time_t source_times[3] = {0}, newest = 0;
    char date[24];
    for (int i = 0; i < 3; i++) {
        quote_t q;
        bool have = dash_quote_get(dash_indices[i].symbol, &q);
        price(w->index_px[i], have ? q.price : NAN, 2);
        percent(w->index_pct[i], change(have ? &q : NULL));
        if (have) {
            source_times[i] = q.asof;
            if (q.asof > newest) newest = q.asof;
        }
        if (!clock_page_active) {
            stamp(date, sizeof(date), source_times[i], "%m-%d %H:%M");
            text(w->index_time[i], have ? date : "暂无报价");
            if (i == 0) ui_chart_refresh(u->chart, have ? &q : NULL, u->cfg.green_up, NAN);
        }
    }
    if (clock_page_active) {
        if (newest) {
            struct tm quote_day;
            bool same_year = clock_ok && cn_tm(newest, &quote_day) && tm.tm_year == quote_day.tm_year;
            stamp(date, sizeof(date), newest, same_year ? "%m-%d %H:%M" : "%Y-%m-%d %H:%M");
            print(w->quote_date, "%s %s", u->net.online ? "最近行情" : "离线快照", date);
        } else text(w->quote_date, "暂无报价");
        for (int i = 0; i < 3; i++) {
            if (source_times[i] && source_times[i] / 60 != newest / 60) {
                stamp(date, sizeof(date), source_times[i], "%m-%d %H:%M");
                text(w->index_time[i], date);
            } else text(w->index_time[i], newest && !source_times[i] ? "暂无报价" : "");
        }
        return;
    }
    /* Count comparable quotes from a single source trading date. The three
     * index components cannot be added to obtain an exchange-wide breadth. */
    time_t watch_date = 0;
    for (int i = 0; i < u->cfg.count; i++) {
        quote_t *q = &u->watch_q[i];
        u->watch_valid[i] = dash_quote_get(u->cfg.watch[i].symbol, q) && isfinite(change(q));
        if (u->watch_valid[i] && q->asof > watch_date) watch_date = q->asof;
    }
    int up = 0, flat = 0, down = 0;
    for (int i = 0; i < u->cfg.count; i++) {
        quote_t *q = &u->watch_q[i];
        if (!u->watch_valid[i] || (q->asof + 28800) / 86400 != (watch_date + 28800) / 86400) continue;
        if (q->price > q->previous) ++up;
        else if (q->price < q->previous) ++down;
        else ++flat;
    }
    int total = up + flat + down;
    if (watch_date) {
        stamp(date, sizeof(date), watch_date, "%m-%d");
        print(w->breadth, "%s · %d只有效", date, total);
    } else text(w->breadth, "0 只有效报价");
    const int counts[] = {up, flat, down};
    const char *const names[] = {"涨", "平", "跌"};
    const unsigned colors[] = {change_color(1), D_MUTED, change_color(-1)};
    int accumulated = 0;
    for (int i = 0; i < 3; ++i) {
        print(w->breadth_count[i], "%s%d", names[i], counts[i]);
        ink(w->breadth_count[i], colors[i]);
        visible(w->breadth_bar[i], counts[i] > 0);
        if (counts[i]) {
            int x = accumulated * (WIDTH - 190) / total;
            accumulated += counts[i];
            lv_obj_set_x(w->breadth_bar[i], 178 + x);
            lv_obj_set_width(w->breadth_bar[i], accumulated * (WIDTH - 190) / total - x);
            fill(w->breadth_bar[i], colors[i]);
        }
    }
}

static void status_update(time_t now)
{
    widgets_t *w = &u->w;
    bool watch = u->page == PAGE_WATCH && !u->menu;
    if (watch) {
        char hm[16];
        stamp(hm, sizeof(hm), now, "%H:%M");
        text(w->date, hm);
        text(w->stage, dash_market_stage(now));
    }
    if (u->message[0] && lv_tick_elaps(u->message_tick) < 2200) { text(w->status, u->message); return; }
    u->message[0] = 0;
    if (u->page == PAGE_DETAIL && !u->menu) {
        char id[16];
        display_symbol(&u->selected, id);
        print(w->status, "%s · %s", id, kinds[u->selected.kind]);
        return;
    }
    if (u->page == PAGE_MARKET && !u->menu && u->heat_page) {
        text(w->status, u->net.online ? dash_market_stage(now) : "离线");
        return;
    }
    const char *status = dash_data_status();
    if (!u->net.online) status = u->net.setup_ap ? "配网热点" : "离线";
    if (watch) { text(w->status, status); return; }
    if (u->page == PAGE_CLOCK && u->menu == M_NONE) {
        clock_status(w->status, status);
        return;
    }
    if (u->page == PAGE_MARKET && !u->menu) {
        print(w->status, "%s · %s", dash_market_stage(now), status);
        return;
    }
    if (u->page == PAGE_PORTFOLIO && !u->menu) {
        bool error = portfolio_source_error(status);
        bool retry = u->pf.count && (!u->net.online || error);
        visible(w->pf_retry, retry);
        int width = retry ? 178 : 249;
        if (lv_obj_get_style_width(w->status, 0) != width) lv_obj_set_width(w->status, width);
        if (!u->net.online) text(w->status, u->net.setup_ap ? "配网热点" : "离线快照");
        else if (error) print(w->status, "源异常 · %s", status);
        else print(w->status, "%s · %s", dash_market_stage(now), status);
        return;
    }
    char hm[16];
    stamp(hm, sizeof(hm), now, "%H:%M");
    print(w->status, "%s  %s", status, hm);
}

static void refresh_visible(void)
{
    if (!u->awake) return;
    if (u->menu == M_FIRST_SETUP) { pairing_update(); return; }
    time_t now = time(NULL);
    status_update(now);
    if (u->menu == M_PAIR) pairing_update();
    else if (u->menu == M_CONFIRM) {
        int secs = LV_MAX(0, 10 - (int)(lv_tick_elaps(u->preview_tick) / 1000));
        print(u->w.confirm, "%d 秒后自动恢复", secs);
    } else if (u->menu == M_NONE) {
        switch (u->page) {
        case PAGE_CLOCK: clock_market_update(now); break;
        case PAGE_MARKET:
            if (u->heat_page) heat_update(); else clock_market_update(now);
            break;
        case PAGE_WATCH: watch_update(now); break;
        case PAGE_PORTFOLIO: portfolio_update(now); portfolio_loading(); break;
        case PAGE_DETAIL: detail_update(); break;
        case PAGE_SETTINGS: {
            text(u->w.options[M_PAIR], u->net.address[0] ? u->net.address : "配网与管理");
            print(u->w.netline, "网络 · %s", u->net.online ? "已连接" : (u->net.setup_ap ? "设备热点" : "离线"));
            board_power_t power;
            if (dash_board_power(&power))
                print(u->w.stage, "电源 · %s%s", power.usb ? "USB" : (power.battery ? "电池" : "未知"), power.charging ? " · 充电中" : "");
            else text(u->w.stage, "电源状态待获取");
            break;
        }
        }
    }
}

static void navigation_bar(void)
{
    lv_obj_t *footer = container(u->frame, D_BODY_X, D_FOOTER_Y, WIDTH, D_FOOTER_H, A_NONE);
    for (int i = 0; i < DASH_TOP_PAGES; ++i) {
        bool selected = i == (int)u->page;
        lv_obj_t *nav = container(footer, i * 86, 0, 80, D_FOOTER_H, A_NAV + i);
        lv_obj_t *name = label(nav, 0, 6, 80, pages[i], selected ? D_AMBER : D_MUTED);
        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
        if (selected) box(nav, 28, D_FOOTER_H - 5, 24, 2, D_AMBER, A_NONE);
    }
}

static void render_page(void)
{
    if (u->watch_view_count && (u->page != PAGE_WATCH || u->menu)) watch_viewport();
    u->page_rebuilt = true;
    lv_obj_clean(u->frame);
    memset(&u->w, 0, sizeof(u->w));
    widgets_t *w = &u->w;
    if (u->menu == M_FIRST_SETUP) {
        w->body = container(u->frame, D_BODY_X, D_BODY_Y, WIDTH, D_DETAIL_BOTTOM - D_BODY_Y, A_NONE);
        pairing_page();
        pairing_update();
        return;
    }
    bool back_button = u->menu || u->page == PAGE_DETAIL;
    if (!u->menu && u->page == PAGE_DETAIL) {
        lv_obj_t *back = box(u->frame, D_BODY_X, 4, 72, 44, BG, A_BACK);
        label(back, 4, 8, 64, "返回", GOLD);
    } else if (back_button) button(u->frame, 32, 4, 71, 46, "返回", A_BACK, false);
    bool clock = u->page == PAGE_CLOCK && u->menu == M_NONE;
    bool watch = u->page == PAGE_WATCH && u->menu == M_NONE;
    int status_x = back_button ? 273 : 237;
    if (clock) {
        box(u->frame, 40, 21, 5, 13, GOLD, A_NONE);
        w->title = label(u->frame, 54, 13, 132, "", GOLD);
        status_x = 187;
    } else if (watch) {
        lv_obj_t *stage = box(u->frame, 42, 14, LV_SIZE_CONTENT, 27, BG, A_NONE);
        lv_obj_set_style_radius(stage, 14, 0);
        lv_obj_set_style_border_width(stage, 1, 0);
        lv_obj_set_style_border_color(stage, lv_color_hex(D_RULE), 0);
        lv_obj_set_style_pad_right(stage, 9, 0);
        box(stage, 8, 9, 6, 6, D_MUTED, A_NONE);
        w->stage = caption(stage, 20, 2, LV_SIZE_CONTENT, "", D_MUTED);
        w->date = label(u->frame, 190, 13, 100, "", D_FG);
        lv_obj_set_style_text_align(w->date, LV_TEXT_ALIGN_CENTER, 0);
        status_x = 290;
    } else if (!u->menu && (u->page == PAGE_MARKET || u->page == PAGE_PORTFOLIO || u->page == PAGE_SETTINGS)) {
        bool settings = u->page == PAGE_SETTINGS;
        bool portfolio = u->page == PAGE_PORTFOLIO;
        unsigned accent = settings ? D_VIOLET : portfolio ? D_BLUE : u->heat_page ? D_AMBER : D_CYAN;
        const char *hdr = settings ? "设置" : portfolio ? "持仓" : u->heat_page ? "板块热力" : "指数行情";
        box(u->frame, 40, 21, 4, 13, accent, A_NONE);
        w->title = label(u->frame, 52, 14, 138, hdr, D_FG);
        status_x = 193;
    } else {
        w->title = label(u->frame, back_button ? 110 : 43, 14, back_button ? 165 : 195,
                         u->menu ? menu_names[u->menu] : pages[u->page], FG);
    }
    lv_obj_t *status_button = box(u->frame, status_x, 3, 442 - status_x, 46, BG,
                                  watch && !u->cfg.count ? A_NONE : A_REFRESH);
    w->status = watch ? caption(status_button, 0, 13, 442 - status_x, "", GRAY) :
                        label(status_button, 0, 10, 442 - status_x, "", GRAY);
    lv_obj_set_style_text_align(w->status, LV_TEXT_ALIGN_RIGHT, 0);
    if (!u->menu && u->page == PAGE_PORTFOLIO) {
        w->pf_retry = box(u->frame, 380, 8, 62, 34, SELECT, A_REFRESH);
        lv_obj_t *retry = caption(w->pf_retry, 0, 6, 62, "重试", D_AMBER);
        lv_obj_set_style_text_align(retry, LV_TEXT_ALIGN_CENTER, 0);
        visible(w->pf_retry, false);
    }
    w->body = container(u->frame, D_BODY_X, D_BODY_Y, WIDTH, back_button ? D_DETAIL_BOTTOM - D_BODY_Y : D_BODY_H, A_NONE);
    lv_obj_set_scroll_dir(w->body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(w->body, LV_SCROLLBAR_MODE_OFF);
    if (!back_button) navigation_bar();
    if (u->menu) menu_page();
    else {
        switch (u->page) {
        case PAGE_CLOCK: clock_page(); break;
        case PAGE_MARKET: market_page(); break;
        case PAGE_WATCH: watch_page(); break;
        case PAGE_PORTFOLIO: portfolio_page(); break;
        case PAGE_SETTINGS: settings_page(); break;
        case PAGE_DETAIL: detail_page(); break;
        }
    }
    u->scroll_restore = true;
    refresh_visible();
    lv_obj_update_layout(u->frame);
    if ((u->page != PAGE_WATCH && u->page != PAGE_PORTFOLIO) || u->menu)
        lv_obj_scroll_to_y(w->body, u->menu ? u->menu_scroll : u->scroll[u->page], LV_ANIM_OFF);
    u->scroll_restore = false;
}

static void activate(int a)
{
    if (!a) return;
    if (a != A_SETUP && a != A_REFRESH) u->auto_home = false;
    if (a >= A_TARGET && a < A_TARGET + 9 && u->menu == M_TEST) {
        int i = a - A_TARGET;
        if (u->next_target == 9) return;
        if (i != u->next_target) { print(u->w.test_status, "触到 %d · 请点 %d", i + 1, u->next_target + 1); return; }
        lv_obj_set_style_bg_color(u->w.target[i], lv_color_hex(CARD), 0);
        ink(lv_obj_get_child(u->w.target[i], 0), GRAY);
        if (++u->next_target == 9) print(u->w.test_status, "%s · 9/9 触点通过", edges[u->edge]);
        else {
            lv_obj_set_style_bg_color(u->w.target[u->next_target], lv_color_hex(SELECT), 0);
            ink(lv_obj_get_child(u->w.target[u->next_target], 0), GOLD);
            print(u->w.test_status, "%d/9 通过 · 请点 %d", u->next_target, u->next_target + 1);
        }
        return;
    }
    if (a >= A_SECTOR && a < A_SECTOR + DASH_SECTOR_MAX) {
        size_t index = (size_t)(a - A_SECTOR);
        if (u->page == PAGE_MARKET && u->heat_page && index < u->sectors.count) {
            snprintf(u->selected_sector, sizeof(u->selected_sector), "%s", u->sectors.rows[index].code);
            heat_update();
        }
    } else if (a >= A_POS && a < A_POS + (int)u->w.pf_row_count) show_security(&u->w.pf_rows[a - A_POS].security);
    else if (a >= A_STOCK && a < A_STOCK + (int)u->w.row_count) show_security(&u->w.rows[a - A_STOCK].security);
    else if (a >= A_CHOICE && a < A_CHOICE + 6) select_option(a - A_CHOICE);
    else if (a >= A_MENU && a <= A_MENU + M_TEST) {
        menu_t m = a - A_MENU;
        sync_config();
        if (mode_allows_menu(m, u->cfg.mode)) open_menu(m);
    } else if (a >= A_PERIOD && a < A_PERIOD + 4) switch_period(a - A_PERIOD);
    else if (a >= A_INDEX && a < A_INDEX + 3) show_security(&dash_indices[a - A_INDEX]);
    else if (a >= A_NAV && a < A_NAV + DASH_TOP_PAGES) navigate(a - A_NAV);
    else {
        switch (a) {
        case A_BACK: back(); break;
        case A_REFRESH: case A_CHART: dash_data_refresh(); notify("更新中"); break;
        case A_SETUP: dash_network_setup(); notify("正在启动热点"); break;
        case A_MARKET: navigate(PAGE_MARKET); break;
        case A_SHOW_INDEX: market_panel(false); break;
        case A_SHOW_HEAT: market_panel(true); break;
        case A_PAIR: open_menu(M_PAIR); break;
        case A_WATCH_SORT:
            switch (watch_order()) {
            case WATCH_DESC: u->watch_sort = WATCH_ASC; break;
            case WATCH_ASC: u->watch_sort = WATCH_MANUAL; break;
            default: u->watch_sort = WATCH_DESC; break;
            }
            text(u->w.watch_sort_lbl, watch_sort_label());
            u->anchor[0] = 0;
            u->scroll[PAGE_WATCH] = 0;
            u->scroll_restore = true;
            watch_update(time(NULL));
            break;
        case A_PF_PRIV: case A_PF_SORT: case A_PF_COL: portfolio_preference(a); break;
        }
    }
}

static int hit(lv_point_t p)
{
    lv_obj_t *target = lv_indev_search_obj(u->frame, &p);
    while (target && target != u->frame) {
        int action = (int)(intptr_t)lv_obj_get_user_data(target);
        if (action) return action;
        target = lv_obj_get_parent(target);
    }
    return A_NONE;
}

static bool over_plot(lv_point_t p)
{
    return !u->menu && (u->page == PAGE_DETAIL || (u->page == PAGE_MARKET && !u->heat_page)) &&
           u->target == A_CHART && ui_chart_contains(u->chart, &p);
}

static void track_touch(lv_point_t p)
{
    int dx = p.x - u->down.x, dy = p.y - u->down.y;
    if (u->gesture == TOUCH_TAP) {
        if (abs(dx) >= 10 || abs(dy) >= 10) {
            if (abs(dx) > abs(dy) * 3 / 2) u->gesture = TOUCH_HORIZONTAL;
            else if (abs(dy) >= abs(dx)) u->gesture = TOUCH_VERTICAL;
            else u->gesture = TOUCH_CANCEL;
        } else if (lv_tick_elaps(u->down_tick) >= 450 && over_plot(u->down) && ui_chart_probe(u->chart, p.x)) {
            u->gesture = TOUCH_PROBE;
        }
    }
    if (u->gesture == TOUCH_PROBE) ui_chart_probe(u->chart, p.x);
    if (u->gesture == TOUCH_VERTICAL && (u->page != PAGE_MARKET || u->menu)) {
        int before = lv_obj_get_scroll_y(u->w.body);
        lv_obj_scroll_to_y(u->w.body, u->start_scroll - dy, LV_ANIM_OFF);
        if (u->page == PAGE_WATCH && !u->menu && lv_obj_get_scroll_y(u->w.body) != before) watch_viewport();
    }
}

/* One transparent capture surface arbitrates horizontal navigation, vertical
 * scrolling and chart probing for the entire press. Tap hit testing uses the
 * actual scrolled LVGL widget tree at both ends of the gesture. */
static void pointer_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING && code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (!u->awake || u->block_touch) {
        if (code == LV_EVENT_RELEASED) u->block_touch = false;
        return;
    }
    if (u->menu == M_FIRST_SETUP) {
        /* No controls here. A held finger must not stall Wi-Fi status polling
         * or turn its release into a tap on the newly opened dashboard. */
        u->active_tick = lv_tick_get();
        return;
    }
    if (code == LV_EVENT_PRESSED) {
        u->touched = true;
        u->down = p;
        u->target = hit(p);
        u->start_scroll = lv_obj_get_scroll_y(u->w.body);
        u->down_tick = u->active_tick = lv_tick_get();
        u->gesture = TOUCH_TAP;
        return;
    }
    if (!u->touched) return;
    if (code != LV_EVENT_PRESS_LOST) track_touch(p);
    u->active_tick = lv_tick_get();
    if (code == LV_EVENT_PRESSING) return;
    if (code == LV_EVENT_RELEASED) {
        int dx = p.x - u->down.x, dy = p.y - u->down.y;
        if (u->gesture == TOUCH_TAP && hit(p) == u->target) u->tap_action = u->target;
        else if (u->gesture == TOUCH_HORIZONTAL && abs(dx) >= 60 && abs(dx) > 3 * abs(dy) / 2) {
            if (u->menu || u->page == PAGE_DETAIL) {
                if (u->down.x <= 28 && dx > 0) u->tap_action = A_BACK;
            } else u->tap_action = A_NAV + ((u->page + (dx < 0 ? 1 : DASH_TOP_PAGES - 1)) % DASH_TOP_PAGES);
        } else if (u->gesture == TOUCH_VERTICAL && u->page == PAGE_MARKET && !u->menu &&
                   abs(dy) >= 60 && abs(dy) > 3 * abs(dx) / 2) {
            lv_area_t content;
            lv_obj_get_coords(u->w.body, &content);
            if (u->down.x >= content.x1 && u->down.x <= content.x2 &&
                u->down.y >= content.y1 && u->down.y <= content.y2)
                u->tap_action = dy < 0 ? A_SHOW_HEAT : A_SHOW_INDEX;
        }
    }
    if (u->tap_action) lv_timer_ready(input_timer);
    if (u->gesture == TOUCH_PROBE) ui_chart_release(u->chart);
    u->touched = false;
    u->release_tick = lv_tick_get();
    if (u->pending) u->edge_touched = true;
    if (u->gesture == TOUCH_VERTICAL) remember_scroll();
}

static bool protected_page(void)
{
    return u->menu != M_NONE || u->page == PAGE_DETAIL || u->page == PAGE_SETTINGS;
}

static void set_power(bool on)
{
    if (u->awake == on) return;
    if (!on && u->menu == M_CONFIRM) open_menu(M_NONE);
    if (u->touched && u->gesture == TOUCH_PROBE) ui_chart_release(u->chart);
    u->tap_action = 0;
    u->touched = false;
    u->pending = false;
    u->block_touch = on;
    if (on) sync_config();  /* Apply phone edits while the panel is still dark. */
    u->wake_edge = on && u->cfg.mode != MODE_FIXED;
    u->awake = on;
    u->active_tick = u->release_tick = lv_tick_get();
    subscription();
    if (u->page == PAGE_WATCH && !u->menu) watch_viewport();
    if (on) {
        if (!u->menu && (u->page == PAGE_PORTFOLIO || u->page == PAGE_DETAIL)) {
            sync_portfolio();  /* A phone can enable privacy while the display is dark. */
            refresh_visible();
            lv_refr_now(lv_display_get_default());
            u->page_rebuilt = false;
        }
        u->refresh_due = true;
        if (u->menu != M_FIRST_SETUP) dash_data_refresh();
    }
    screen_power();
}

static void board_event(input_t ev)
{
    if (ev.action == INPUT_POWER) { set_power(!u->awake); return; }
    if (!u->awake) return;
    if (ev.action == INPUT_EDGE) {
        if ((unsigned)ev.edge > EDGE_BOTTOM || u->menu == M_TEST) return;
        bool rotation_only = u->wake_edge;
        u->wake_edge = false;
        u->pending_edge = ev.edge;
        u->may_map = !rotation_only && u->cfg.mode == MODE_EDGE_PAGES && !protected_page();
        u->pending = true;
        u->edge_touched = u->touched;
        return;
    }
    if (u->touched) return;
    u->active_tick = lv_tick_get();
    if (u->menu == M_FIRST_SETUP) return;
    u->auto_home = false;
    switch (ev.action) {
    case INPUT_NEXT:
        if (u->menu) back();
        else if (u->page == PAGE_DETAIL) switch_period((u->period + 1) % 4);
        else navigate((u->page + 1) % DASH_TOP_PAGES);
        break;
    case INPUT_HOME: navigate(PAGE_MARKET); break;
    case INPUT_BACK: back(); break;
    case INPUT_REFRESH: activate(A_REFRESH); break;
    default: break;
    }
}

static void apply_edge(void)
{
    if (!u->pending || u->touched || (u->edge_touched && lv_tick_elaps(u->release_tick) < 600)) return;
    /* The sensor can see a phone's mode change before the UI polls it, or
     * a held touch can postpone a sample until its mode no longer applies. */
    sync_config();
    u->pending = false;
    if (u->cfg.mode == MODE_FIXED || u->pending_edge == u->edge) return;
    u->edge = u->pending_edge;
    dash_board_orientation(u->edge);
    if (u->may_map && !protected_page() && u->edge != EDGE_BOTTOM) {
        page_t p = u->cfg.edge_page[u->edge];
        if (p <= PAGE_PORTFOLIO && p != u->page) { u->auto_home = false; navigate(p); return; }
    }
}

static void sync_config(void)
{
    dash_config_get(&u->fresh);
    if (u->fresh.revision == u->cfg.revision) return;
    remember_scroll();
    bool preview = u->menu == M_CONFIRM;
    bool update_watch = u->page == PAGE_WATCH && !u->menu && u->cfg.count && u->fresh.count;
    bool unavailable = !mode_allows_menu(u->menu, u->fresh.mode);
    if (u->cfg.mode != u->fresh.mode) u->may_map = false;
    if (u->cfg.sort_by_change != u->fresh.sort_by_change) u->watch_sort = WATCH_DEFAULT;
    u->cfg = u->fresh;
    if (preview) cancel_preview();
    if (preview || unavailable) u->menu = M_NONE;
    if (u->cfg.mode == MODE_FIXED) {
        u->pending = false;
        if (u->edge != u->cfg.edge) { u->edge = u->cfg.edge; dash_board_orientation(u->edge); }
    }
    if (u->page == PAGE_DETAIL) {
        for (int i = 0; i < u->cfg.count; i++)
            if (!strcmp(u->selected.symbol, u->cfg.watch[i].symbol)) { u->selected = u->cfg.watch[i]; break; }
    }
    subscription();
    if (update_watch) {
        bind_watch_histories();
        text(u->w.watch_sort_lbl, watch_sort_label());
        u->scroll_restore = true;
        watch_update(time(NULL));
    } else if (u->menu != M_PAIR && u->menu != M_FIRST_SETUP) render_page();
    if (unavailable) notify("模式已更新");
    screen_power();
}

static void sync_portfolio(void)
{
    dash_portfolio_get(&u->pf_fresh);
    if (u->pf_fresh.revision == u->pf.revision) return;
    if (u->touched) {
        if (u->pf_fresh.privacy_mask == u->pf.privacy_mask) return;  /* Freeze order under the finger. */
        if (u->gesture == TOUCH_PROBE) ui_chart_release(u->chart);
        u->touched = false;
        u->block_touch = true;  /* Discard the release on the old contents. */
    }
    remember_scroll();
    bool was_empty = u->pf.count == 0;
    u->pf = u->pf_fresh;
    u->pf_dirty = true;
    if (u->menu) return;
    if (u->page == PAGE_PORTFOLIO && was_empty != (u->pf.count == 0)) {
        u->scroll[PAGE_PORTFOLIO] = 0;
        u->pf_anchor[0] = 0;
        render_page();
    } else if (u->page == PAGE_DETAIL) {
        u->detail_position = find_position(u->selected.symbol);
        bool rebuild = (u->detail_position != NULL) != (u->w.holding_summary != NULL);
        if (u->detail_position) {
            const security_t *s = &u->detail_position->security;
            rebuild |= u->selected.kind != s->kind || strcmp(u->selected.name, s->name) != 0;
            u->selected = *s;
        }
        if (rebuild) { subscription(); render_page(); }
    }
}

static void sync_store(void)
{
    uint32_t config_rev, portfolio_rev;
    dash_store_revisions(&config_rev, &portfolio_rev);
    if (!u->touched && config_rev != u->cfg.revision) sync_config();
    if (portfolio_rev != u->pf.revision) sync_portfolio();
}

static void update_ui(void)
{
    if (u->tap_action) { int a = u->tap_action; u->tap_action = 0; activate(a); }
    input_t ev;
    while (take_input(&ev)) board_event(ev);
    if (!u->awake) return;
    if (u->marker_fading && u->w.market_marker[0]) market_indicator();
    if (u->block_touch) {
        lv_indev_t *touch = board_display_get_touch();
        if ((!touch || lv_indev_get_state(touch) == LV_INDEV_STATE_RELEASED) && lv_tick_elaps(u->active_tick) > 200) u->block_touch = false;
    }
    if (u->touched) {
        if (!u->menu && (u->page == PAGE_PORTFOLIO || u->page == PAGE_DETAIL) && lv_tick_elaps(u->refresh_tick) >= 650) {
            u->refresh_tick = lv_tick_get();
            sync_store();
            if (!u->touched) refresh_visible();  /* A phone privacy change also masks a held chart. */
        }
        return;
    }
    if (u->menu != M_FIRST_SETUP && u->cfg.sleep_sec &&
        lv_tick_elaps(u->active_tick) >= 1000U * u->cfg.sleep_sec) { set_power(false); return; }
    if (u->menu == M_CONFIRM && lv_tick_elaps(u->preview_tick) >= 10000) { open_menu(M_NONE); notify("已恢复方向"); }
    apply_edge();
    if (!u->menu && u->page == PAGE_PORTFOLIO && u->pf_waiting && lv_tick_elaps(u->pf_wait_tick) >= 300 &&
        (!u->w.pf_skeleton || lv_obj_has_flag(u->w.pf_skeleton, LV_OBJ_FLAG_HIDDEN))) u->refresh_due = true;
    if (!u->refresh_due && (lv_tick_elaps(u->refresh_tick) < 650 || lv_tick_elaps(u->release_tick) < 400)) return;
    u->refresh_due = false;
    u->refresh_tick = lv_tick_get();
    dash_network_status(&u->net);
    sync_store();
    screen_power(); /* The board's USB/battery snapshot can change without a settings revision. */
    if (u->first_wifi_notice && u->net.wifi_configured && u->net.online && !u->net.setup_ap) {
        u->first_wifi_notice = false;
        notify("Wi-Fi 已连接");
    }
    if (u->menu == M_FIRST_SETUP) {
        if (u->net.wifi_configured) {
            u->active_tick = lv_tick_get();
            navigate(initial_page());
            return;
        }
    } else if (u->auto_home && u->net.online) {
        struct tm tm;
        if (cn_tm(time(NULL), &tm)) {
            u->auto_home = false;
            page_t p = initial_page();
            if (p != u->page) { navigate(p); return; }
        }
    }
    refresh_visible();
}

static void timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!ui_worker) ui_worker = xTaskGetCurrentTaskHandle();
    update_ui();
    if (!u->awake) {
        dash_board_ui_idle();
    } else if (u->page_rebuilt) {
        u->page_rebuilt = false;
        lv_refr_now(lv_display_get_default());
    }
}

esp_err_t dash_ui_start(void)
{
    if (u) return ESP_ERR_INVALID_STATE;
    ui_t *state = heap_caps_calloc(1, sizeof(*state), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!state) return ESP_ERR_NO_MEM;
    state->chart = ui_chart_create();
    if (!state->chart) { heap_caps_free(state); return ESP_ERR_NO_MEM; }
    esp_err_t lock_err = esp_lv_adapter_lock(2000);
    if (lock_err != ESP_OK) { ui_chart_destroy(state->chart); heap_caps_free(state); return lock_err; }
    lv_display_t *display = lv_display_get_default();
    if (!display) {
        esp_lv_adapter_unlock(); ui_chart_destroy(state->chart); heap_caps_free(state); return ESP_ERR_INVALID_STATE;
    }
    lv_timer_t *timer = lv_timer_create(timer_cb, 30, NULL);
    if (!timer) { esp_lv_adapter_unlock(); ui_chart_destroy(state->chart); heap_caps_free(state); return ESP_ERR_NO_MEM; }
    input_timer = timer;
    u = state;
    dash_config_get(&u->cfg);
    dash_portfolio_get(&u->pf);
    dash_network_status(&u->net);
    u->awake = u->auto_home = true;
    u->active_tick = u->market_page_tick = lv_tick_get();
    if (u->net.wifi_configured) u->page = initial_page();
    else { u->menu = M_FIRST_SETUP; u->page = PAGE_SETTINGS; u->first_wifi_notice = true; }
    u->origin = PAGE_MARKET;
    u->edge = u->cfg.edge;
    u->screen = lv_screen_active();
    lv_obj_set_style_pad_all(u->screen, 0, 0);
    lv_obj_set_style_text_font(u->screen, &dash_font, 0);
    lv_obj_set_style_text_color(u->screen, lv_color_hex(FG), 0);
    lv_obj_set_style_bg_color(u->screen, lv_color_black(), 0);
    lv_obj_remove_flag(u->screen, LV_OBJ_FLAG_SCROLLABLE);
    u->frame = box(u->screen, 0, 0, 480, 480, BG, A_NONE);
    subscription();
    render_page();
    u->surface = container(u->screen, 0, 0, 480, 480, A_NONE);
    lv_obj_add_flag(u->surface, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_add_event_cb(u->surface, pointer_event, LV_EVENT_ALL, NULL);
    dash_board_orientation(u->edge);
    /* The panel starts dark. Submit the first page before raising brightness. */
    lv_refr_now(display);
    u->page_rebuilt = false;
    screen_power();
    esp_lv_adapter_unlock();
    return ESP_OK;
}
