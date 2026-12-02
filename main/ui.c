#include "dashboard.h"
#include "board.h"
#include "board_display.h"
#include "ui_chart.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/esp-bsp.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "lvgl.h"

LV_FONT_DECLARE(dash_font);
#if LV_FONT_MONTSERRAT_48
#define BIG &lv_font_montserrat_48
#elif LV_FONT_MONTSERRAT_40
#define BIG &lv_font_montserrat_40
#else
#define BIG &dash_font
#endif
#if LV_FONT_MONTSERRAT_24
#define NUMBER &lv_font_montserrat_24
#else
#define NUMBER &dash_font
#endif

enum { WIDTH = 424, BG = 0, CARD = 0x141419, SELECT = 0x302b1a, FG = 0xf2f2f4,
       GRAY = 0xb3b4bf, GOLD = 0xf0b90b, RED = 0xf6465d, GREEN = 0x0ecb81 };
static const char *const pages[] = {"时钟", "大盘", "自选", "设置", "证券详情"};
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
    M_MAP_RIGHT, M_SOURCE, M_REFRESH, M_COLOR, M_BRIGHT, M_SLEEP, M_DIM, M_SORT, M_TEST, M_FIRST_SETUP } menu_t;
typedef enum { A_NONE, A_BACK, A_REFRESH, A_SETUP, A_MARKET, A_PAIR, A_CHART,
    A_NAV = 10, A_INDEX = 20, A_PERIOD = 30, A_MENU = 40, A_CHOICE = 70, A_STOCK = 100, A_TARGET = 130 } action_t;
typedef enum { TOUCH_TAP, TOUCH_VERTICAL, TOUCH_HORIZONTAL, TOUCH_PROBE, TOUCH_CANCEL } gesture_t;
typedef struct {
    lv_obj_t *box, *name, *code, *price, *pct;
    security_t security;
} row_t;
typedef struct {
    lv_obj_t *title, *status, *body, *footer, *nav[4], *hint, *toolbar;
    lv_obj_t *big, *date, *stage, *quote_date, *breadth;
    lv_obj_t *index_px[3], *index_pct[3], *index_time[3];
    lv_obj_t *chg, *src_time, *get_time, *chart_time, *fields[6], *book, *book_px[10], *book_size[10], *tabs[4];
    lv_obj_t *options[M_TEST + 1], *netline, *ap, *address, *code, *qr, *confirm, *test_status, *target[9];
    char qr_value[72];
    row_t rows[DASH_WATCH_MAX];
    unsigned row_count;
} widgets_t;

typedef struct {
    dash_config_t cfg, fresh, edit;
    network_status_t net;
    lv_obj_t *screen, *frame, *surface;
    ui_chart_t *chart;
    widgets_t w;
    page_t page, origin;
    menu_t menu;
    chart_period_t period;
    security_t selected;
    key_edge_t edge, pending_edge, preview_from;
    bool awake, touched, block_touch, pending, may_map, auto_home;
    bool refresh_due, scroll_restore, wake_edge, edge_touched, first_wifi_notice;
    uint32_t active_tick, release_tick, refresh_tick, preview_tick, message_tick;
    int scroll[5], menu_scroll, start_scroll, target, tap_action;
    lv_point_t down;
    uint32_t down_tick;
    gesture_t gesture;
    char message[64], anchor[10];
    int anchor_offset, next_target;
    quote_t watch_q[DASH_WATCH_MAX];
    bool watch_valid[DASH_WATCH_MAX];
    uint8_t order[DASH_WATCH_MAX];
} ui_t;
static ui_t *u;

/* The board worker can run before the display has mounted. This bounded FIFO
 * has static lifetime; the producer never enters LVGL or dereferences u. */
typedef struct { board_action_t action; key_edge_t edge; } input_t;
static input_t fifo[32];
static unsigned rd, used;
static portMUX_TYPE input_lock = portMUX_INITIALIZER_UNLOCKED;

void dash_ui_input(board_action_t action, key_edge_t edge)
{
    portENTER_CRITICAL(&input_lock);
    unsigned last = (rd + used + 31) % 32;
    if (action == INPUT_EDGE && used && fifo[last].action == INPUT_EDGE) fifo[last].edge = edge;
    else if (used < 32) { fifo[(rd + used++) % 32] = (input_t){action, edge}; }
    portEXIT_CRITICAL(&input_lock);
}

static bool take_input(input_t *out)
{
    portENTER_CRITICAL(&input_lock);
    bool have = used != 0;
    if (have) { *out = fifo[rd]; rd = (rd + 1) % 32; --used; }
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
    if (show) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, unsigned fill, int action)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(fill), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, fill ? 9 : 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    if (action) {
        lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(o, (void *)(intptr_t)action);
    }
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

static void notify(const char *msg)
{
    snprintf(u->message, sizeof(u->message), "%s", msg);
    u->message_tick = lv_tick_get();
    if (u->w.status) text(u->w.status, msg);
}

static void subscription(void)
{
    dash_data_view(u->page, u->page == PAGE_DETAIL ? &u->selected : NULL, u->period,
                   u->awake && u->menu != M_FIRST_SETUP);
}

static void screen_power(void)
{
    uint8_t b = u->cfg.brightness;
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
static void apply_layout(void);
static void sync_config(void);

static void remember_scroll(void)
{
    if (!u->w.body) return;
    int y = lv_obj_get_scroll_y(u->w.body);
    if (u->menu) { u->menu_scroll = y; return; }
    u->scroll[u->page] = y;
    if (u->page == PAGE_WATCH && (unsigned)(y / 64) < u->w.row_count) {
        snprintf(u->anchor, sizeof(u->anchor), "%s", u->w.rows[y / 64].security.symbol);
        u->anchor_offset = y % 64;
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
    if (page != PAGE_DETAIL) u->period = PERIOD_MINUTE;
    subscription();
    render_page();
    screen_power();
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

static void switch_period(chart_period_t p)
{
    if (u->period == p) return;
    u->period = p;
    subscription();
    for (int i = 0; i < 4; i++) {
        lv_obj_t *tab = u->w.tabs[i];
        lv_obj_set_style_bg_color(tab, lv_color_hex(i == (int)p ? SELECT : CARD), 0);
        ink(lv_obj_get_child(tab, 0), i == (int)p ? GOLD : FG);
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
    lv_obj_t *p = box(u->w.body, 0, y, WIDTH, UI_CHART_HEIGHT, CARD, A_CHART);
    ui_chart_mount(u->chart, p, 0, s, u->period);
}

static void clock_page(void)
{
    widgets_t *w = &u->w;
    w->big = label(w->body, 12, 9, 400, "", FG);
    numeric(w->big, BIG);
    lv_obj_set_style_text_align(w->big, LV_TEXT_ALIGN_CENTER, 0);
    w->date = label(w->body, 0, 82, WIDTH, "", GRAY);
    w->stage = label(w->body, 0, 121, WIDTH, "", GOLD);
    lv_obj_set_style_text_align(w->date, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_align(w->stage, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *summary = box(w->body, 0, 173, WIDTH, 147, CARD, A_MARKET);
    for (int i = 0; i < 3; i++) {
        int x = 12 + i * 137;
        label(summary, x, 13, 132, dash_indices[i].name, FG);
        w->index_pct[i] = label(summary, x, 48, 132, "", GRAY);
        numeric(w->index_pct[i], NUMBER);
        w->index_time[i] = label(summary, x, 83, 132, "", GRAY);
    }
    w->quote_date = label(summary, 12, 114, 400, "", GRAY);
}

static void market_page(void)
{
    widgets_t *w = &u->w;
    for (int i = 0; i < 3; i++) {
        lv_obj_t *card = box(w->body, 143 * i, 0, 138, 104, CARD, A_INDEX + i);
        label(card, 8, 3, 126, dash_indices[i].name, FG);
        w->index_px[i] = label(card, 8, 28, 126, "", FG);
        numeric(w->index_px[i], NUMBER);
        w->index_pct[i] = label(card, 8, 55, 126, "", GRAY);
        w->index_time[i] = label(card, 8, 79, 126, "", GRAY);
    }
    mount_chart(&dash_indices[0], 110);
    lv_obj_t *summary = box(w->body, 0, 310, WIDTH, 37, CARD, A_NAV + PAGE_WATCH);
    w->breadth = label(summary, 10, 5, 408, "", FG);
}

static void watch_page(void)
{
    widgets_t *w = &u->w;
    w->toolbar = button(u->frame, 28, 52, 214, 46, u->cfg.sort_by_change ? "排序 · 涨幅降序" : "排序 · 手动顺序", A_MENU + M_SORT, false);
    button(u->frame, 248, 52, 204, 46, "手机管理", A_PAIR, false);
    if (!u->cfg.count) {
        label(w->body, 12, 42, 395, "自选列表为空", FG);
        button(w->body, 12, 92, 265, 54, "用手机添加证券", A_PAIR, true);
    }
}

static void create_row(row_t *r, unsigned slot)
{
    r->box = box(u->w.body, 0, slot * 64, WIDTH, 61, CARD, A_STOCK + (int)slot);
    r->name = label(r->box, 10, 3, 184, "", FG);
    lv_label_set_long_mode(r->name, LV_LABEL_LONG_MODE_DOTS);
    r->code = label(r->box, 10, 32, 410, "", GRAY);
    r->price = label(r->box, 190, 2, 110, "", FG);
    numeric(r->price, NUMBER);
    lv_obj_set_style_text_align(r->price, LV_TEXT_ALIGN_RIGHT, 0);
    r->pct = label(r->box, 302, 5, 114, "", GRAY);
    lv_obj_set_style_text_align(r->pct, LV_TEXT_ALIGN_RIGHT, 0);
}

static void watch_update(void)
{
    widgets_t *w = &u->w;
    int count = u->cfg.count;
    if (!count) return;
    if (!u->scroll_restore) remember_scroll();
    for (int i = 0; i < count; i++) {
        u->watch_valid[i] = dash_quote_get(u->cfg.watch[i].symbol, &u->watch_q[i]);
        int j = i;
        double pct = u->watch_valid[i] ? change(&u->watch_q[i]) : NAN;
        while (u->cfg.sort_by_change && isfinite(pct) && j > 0) {
            int prev = u->order[j - 1];
            double other = u->watch_valid[prev] ? change(&u->watch_q[prev]) : NAN;
            if (isfinite(other) && other >= pct) break;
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
        quote_t *q = u->watch_valid[i] ? &u->watch_q[i] : NULL;
        if (strcmp(r->security.symbol, s->symbol) || strcmp(r->security.name, s->name)) lv_label_set_text(r->name, s->name);
        r->security = *s;
        char id[16], asof[28];
        display_symbol(s, id);
        stamp(asof, sizeof(asof), q ? q->asof : 0, "%m-%d %H:%M");
        if (q) print(r->code, "%s   行情 %s", id, asof);
        else print(r->code, "%s   暂无报价", id);
        price(r->price, q ? q->price : NAN, precision(s));
        percent(r->pct, change(q));
        if (!strcmp(s->symbol, u->anchor)) target = j * 64 + u->anchor_offset;
    }
    w->row_count = count;
    lv_obj_update_layout(w->body);
    if (lv_obj_get_scroll_y(w->body) != target) lv_obj_scroll_to_y(w->body, target, LV_ANIM_OFF);
    u->scroll_restore = false;
}

static const char *const field_names[] = {"今开", "最高", "最低", "昨收", "成交量", "成交额"};

static void detail_page(void)
{
    widgets_t *w = &u->w;
    char id[16];
    display_symbol(&u->selected, id);
    lv_obj_t *name = label(w->body, 4, 0, WIDTH - 8, u->selected.name, FG);
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_height(name, LV_SIZE_CONTENT);
    lv_obj_update_layout(name);
    int y = lv_obj_get_height(name);
    w->big = label(w->body, 2, y, 255, "", FG);
    numeric(w->big, BIG);
    print(label(w->body, 262, y + 1, 160, "", GRAY), "%s %s", id, kinds[u->selected.kind]);
    w->chg = label(w->body, 244, y + 28, 178, "", FG);
    lv_obj_set_style_text_align(w->chg, LV_TEXT_ALIGN_RIGHT, 0);
    y += (BIG)->line_height + 2;
    w->src_time = label(w->body, 4, y, 418, "", GRAY);
    w->get_time = label(w->body, 4, y + 25, 418, "", GRAY);
    y += 53;
    for (int i = 0; i < 4; i++)
        w->tabs[i] = button(w->body, i * 107, y, 102, 46, periods[i], A_PERIOD + i, i == (int)u->period);
    y += 51;
    mount_chart(&u->selected, y);
    y += UI_CHART_HEIGHT + 4;
    w->chart_time = label(w->body, 4, y, 418, "", GRAY);
    y += 34;
    lv_obj_t *fields = box(w->body, 0, y, WIDTH, 108, CARD, A_NONE);
    for (int i = 0; i < 6; i++) w->fields[i] = label(fields, 10 + 208 * (i % 2), 5 + (i / 2) * 34, 204, "", FG);
    y += 115;
    w->book = box(w->body, 0, y, WIDTH, 38 + 30 * 10, CARD, A_NONE);
    label(w->book, 10, 4, 110, "五档盘口", GRAY);
    lv_obj_t *phead = label(w->book, 108, 4, 122, "价格", GRAY);
    lv_obj_t *shead = label(w->book, 244, 4, 168, u->selected.kind == ASSET_ETF ? "数量(份)" : "数量(股)", GRAY);
    lv_obj_set_style_text_align(phead, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_align(shead, LV_TEXT_ALIGN_RIGHT, 0);
    for (int i = 0; i < 10; i++) {
        int row_y = 37 + i * 30;
        print(label(w->book, 12, row_y, 80, "", GRAY), "%s%d", i < 5 ? "卖" : "买", i < 5 ? 5 - i : i - 4);
        w->book_px[i] = label(w->book, 108, row_y, 122, "", FG);
        w->book_size[i] = label(w->book, 244, row_y, 168, "", FG);
        lv_obj_set_style_text_align(w->book_px[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_align(w->book_size[i], LV_TEXT_ALIGN_RIGHT, 0);
    }
    visible(w->book, false);
}

static void detail_update(void)
{
    widgets_t *w = &u->w;
    quote_t quote;
    quote_t *q = dash_quote_get(u->selected.symbol, &quote) ? &quote : NULL;
    int digits = precision(&u->selected);
    price(w->big, q ? q->price : NAN, digits);
    double pct = change(q);
    ink(w->big, change_color(pct));
    if (isfinite(pct)) print(w->chg, "%+.*f  %+.2f%%", digits, q->price - q->previous, pct);
    else text(w->chg, "—");
    ink(w->chg, change_color(pct));
    char asof[30], fetched[30];
    stamp(asof, sizeof(asof), q ? q->asof : 0, "%Y-%m-%d %H:%M:%S");
    stamp(fetched, sizeof(fetched), q ? q->fetched : 0, "%m-%d %H:%M:%S");
    if (q) print(w->src_time, "行情时间 %s · %s", asof, q->source);
    else text(w->src_time, "暂无报价");
    print(w->get_time, "设备更新 %s%s", fetched, q && !u->net.online ? " · 离线快照" : "");
    const double v[] = {q ? q->open : NAN, q ? q->high : NAN, q ? q->low : NAN,
                        q ? q->previous : NAN, q ? q->volume : NAN, q ? q->amount : NAN};
    for (int i = 0; i < 6; i++) {
        char val[48];
        if (i == 5) compact_amount(val, sizeof(val), v[i], "元");
        else if (i == 4 && (u->selected.kind == ASSET_STOCK || u->selected.kind == ASSET_ETF))
            compact_amount(val, sizeof(val), v[i], u->selected.kind == ASSET_STOCK ? "股" : "份");
        else if (i < 4 && isfinite(v[i]) && v[i] > 0) snprintf(val, sizeof(val), "%.*f", digits, v[i]);
        else snprintf(val, sizeof(val), "—");
        print(w->fields[i], "%s  %s", field_names[i], val);
    }
    bool book = false;
    if (q && (u->selected.kind == ASSET_STOCK || u->selected.kind == ASSET_ETF)) {
        for (int i = 0; i < 10; i++) {
            bool sell = i < 5;
            int index = sell ? 4 - i : i - 5;
            double bp = sell ? q->ask[index] : q->bid[index];
            double size = sell ? q->ask_size[index] : q->bid_size[index];
            if (isfinite(bp) && bp > 0 && isfinite(size) && size > 0) {
                price(w->book_px[i], bp, digits);
                print(w->book_size[i], "%.0f", size);
                book = true;
            } else { text(w->book_px[i], "—"); text(w->book_size[i], "—"); }
        }
    }
    visible(w->book, book);
    ui_chart_refresh(u->chart, q, u->cfg.green_up);
    stamp(fetched, sizeof(fetched), ui_chart_fetched(u->chart), "%m-%d %H:%M:%S");
    print(w->chart_time, "图表更新 %s · 腾讯", fetched);
}

static const char *const menu_names[] = {
    "", "手机管理", "摆放模式", "固定方向", "确认方向", "USB-C 边朝下", "按键在左时", "按键在右时",
    "快照数据源", "刷新间隔", "涨跌颜色", "亮度", "自动熄屏", "低亮时钟", "自选排序", "九点触控"
};
static const int refresh_options[] = {5, 10, 30};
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
    case M_SORT: s = v ? "涨幅降序" : "手动顺序"; break;
    default: break;
    }
    snprintf(out, cap, "%s", s);
}

static int option_count(menu_t m)
{
    switch (m) {
    case M_MODE: case M_MAP_TOP: case M_MAP_LEFT: case M_MAP_RIGHT: case M_SOURCE: case M_REFRESH: return 3;
    case M_EDGE: return 4;
    case M_BRIGHT: return 5;
    case M_SLEEP: return 6;
    default: return 2;
    }
}

static int option_value(menu_t m, int i)
{
    if (m == M_REFRESH) return refresh_options[i];
    if (m == M_BRIGHT) return bright_options[i];
    if (m == M_SLEEP) return sleep_options[i];
    return i;
}

static void settings_page(void)
{
    widgets_t *w = &u->w;
    int y = 0;
    for (menu_t m = M_PAIR; m <= M_TEST; ++m) {
        if (m == M_CONFIRM || !mode_allows_menu(m, u->cfg.mode)) continue;
        lv_obj_t *p = box(w->body, 0, y, WIDTH, 54, CARD, m == M_PAIR ? A_PAIR : A_MENU + m);
        label(p, 12, 13, 192, menu_names[m], FG);
        w->options[m] = label(p, 168, 13, 243, "", GOLD);
        lv_obj_set_style_text_align(w->options[m], LV_TEXT_ALIGN_RIGHT, 0);
        if (m != M_PAIR) {
            char val[48];
            option_text(val, sizeof(val), m, setting_value(m, &u->cfg));
            text(w->options[m], val);
        }
        y += 59;
    }
    w->netline = label(w->body, 7, y, 412, "", GRAY);
    w->stage = label(w->body, 7, y + 32, 412, "", GRAY);
    print(label(w->body, 7, y + 66, 412, "", FG), "当前%s · 快捷键", edges[u->edge]);
    label(w->body, 7, y + 97, 412, "IO18 下一页 / 长按回大盘", GRAY);
    label(w->body, 7, y + 127, 412, "PWR 熄屏或唤醒", GRAY);
    label(w->body, 7, y + 157, 412, "BOOT 返回 / 长按刷新", GRAY);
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
        label(w->body, 157, 207, 263, "输入配对码管理自选", GRAY);
        button(w->body, 157, 251, 254, 50, "开启配网热点", A_SETUP, false);
        button(w->body, 6, 316, 405, 49, "返回看板", A_BACK, false);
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
        button(u->w.body, 0, 59 * i, WIDTH, 54, s, A_CHOICE + i, val == setting_value(u->menu, &u->cfg));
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
    u->menu = M_NONE;
    if (m == M_SOURCE || m == M_REFRESH) dash_data_refresh();
    render_page();
    screen_power();
    notify("已保存");
}

static void clock_market_update(time_t now)
{
    widgets_t *w = &u->w;
    const char *stage = dash_market_stage(now);
    struct tm tm;
    bool clock_ok = cn_tm(now, &tm);
    if (u->page == PAGE_CLOCK) {
        if (clock_ok) {
            print(w->big, "%02d:%02d", tm.tm_hour, tm.tm_min);
            print(w->date, "%04d-%02d-%02d   星期%s", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, weekdays[tm.tm_wday]);
            if (u->cfg.dim_clock) {
                int d = (tm.tm_min / 2) % 5;
                lv_obj_set_pos(w->big, 8 + 2 * d, 9 + d);
            }
        } else { text(w->big, "--:--"); text(w->date, "北京时间 · 待校时"); }
        text(w->stage, stage);
    }
    time_t newest = 0;
    for (int i = 0; i < 3; i++) {
        quote_t q;
        bool have = dash_quote_get(dash_indices[i].symbol, &q);
        percent(w->index_pct[i], change(have ? &q : NULL));
        if (have && q.asof > newest) newest = q.asof;
        char asof[24];
        stamp(asof, sizeof(asof), have ? q.asof : 0, "%m-%d %H:%M");
        text(w->index_time[i], have ? asof : "暂无报价");
        if (u->page == PAGE_MARKET) {
            price(w->index_px[i], have ? q.price : NAN, 2);
            if (i == 0) ui_chart_refresh(u->chart, have ? &q : NULL, u->cfg.green_up);
        }
    }
    char date[24];
    stamp(date, sizeof(date), newest, "%Y-%m-%d");
    if (u->page == PAGE_CLOCK) {
        print(w->quote_date, "最近行情 %s%s", date, newest && !u->net.online ? " · 离线快照" : "");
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
    print(w->title, "大盘 · %s", stage);
    if (watch_date) {
        stamp(date, sizeof(date), watch_date, "%m-%d");
        print(w->breadth, "%s 自选%d只有效报价 · 涨%d 平%d 跌%d", date, up + flat + down, up, flat, down);
    } else text(w->breadth, "自选 · 0 只有效报价");
}

static void status_update(time_t now)
{
    widgets_t *w = &u->w;
    if (u->message[0] && lv_tick_elaps(u->message_tick) < 2200) { text(w->status, u->message); return; }
    u->message[0] = 0;
    const char *status = dash_data_status();
    if (!u->net.online) status = u->net.setup_ap ? "配网热点" : "离线";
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
        case PAGE_CLOCK: case PAGE_MARKET: clock_market_update(now); break;
        case PAGE_WATCH: watch_update(); break;
        case PAGE_DETAIL: detail_update(); break;
        case PAGE_SETTINGS: {
            text(u->w.options[M_PAIR], u->net.address[0] ? u->net.address : "配网与管理");
            print(u->w.netline, "网络 · %s", u->net.online ? "已连接" : (u->net.setup_ap ? "设备热点" : "离线"));
            bool usb, battery, charging;
            if (dash_board_power(&usb, &battery, &charging))
                print(u->w.stage, "电源 · %s%s", usb ? "USB" : (battery ? "电池" : "未知"), charging ? " · 充电中" : "");
            else text(u->w.stage, "电源状态待获取");
            break;
        }
        }
    }
}

static void apply_layout(void)
{
    if (u->menu == M_FIRST_SETUP) return;
    widgets_t *w = &u->w;
    bool top = u->edge == EDGE_TOP;
    bool tabs = u->page != PAGE_DETAIL && u->menu == M_NONE;
    int y = u->page == PAGE_WATCH && !u->menu ? 104 : 52;
    int foot = top ? 403 : 422;
    int bottom = tabs ? foot - 4 : (top ? 435 : 457);
    lv_obj_set_pos(w->body, 28, y);
    lv_obj_set_size(w->body, WIDTH, bottom - y);
    lv_obj_set_y(w->footer, foot);
    visible(w->footer, tabs);
    visible(w->hint, top);
    if (top) {
        const char *key = u->menu ? "返回" : u->page == PAGE_DETAIL ? "周期" : "翻页";
        print(w->hint, "IO18 %s     PWR 息屏     BOOT 返回", key);
    }
}

static void render_page(void)
{
    lv_obj_clean(u->frame);
    memset(&u->w, 0, sizeof(u->w));
    widgets_t *w = &u->w;
    if (u->menu == M_FIRST_SETUP) {
        w->body = box(u->frame, 28, 52, WIDTH, 376, BG, A_NONE);
        pairing_page();
        pairing_update();
        return;
    }
    bool back_button = u->menu || u->page == PAGE_DETAIL;
    if (back_button) button(u->frame, 32, 4, 71, 46, "返回", A_BACK, false);
    w->title = label(u->frame, back_button ? 110 : 43, 14, back_button ? 165 : 195,
                     u->menu ? menu_names[u->menu] : pages[u->page], FG);
    lv_obj_t *status_button = box(u->frame, back_button ? 273 : 237, 3, back_button ? 169 : 205, 46, BG, A_REFRESH);
    w->status = label(status_button, 0, 10, lv_obj_get_style_width(status_button, 0), "", GRAY);
    lv_obj_set_style_text_align(w->status, LV_TEXT_ALIGN_RIGHT, 0);
    w->body = box(u->frame, 28, 52, WIDTH, 347, BG, A_NONE);
    lv_obj_set_scroll_dir(w->body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(w->body, LV_SCROLLBAR_MODE_OFF);
    w->footer = box(u->frame, 28, 403, WIDTH, 46, BG, A_NONE);
    for (int i = 0; i < 4; i++) w->nav[i] = button(w->footer, i * 107, 0, 102, 46, pages[i], A_NAV + i, i == (int)u->page);
    w->hint = label(u->frame, 36, 450, 408, "", GRAY);
    lv_obj_set_style_text_align(w->hint, LV_TEXT_ALIGN_CENTER, 0);
    if (u->menu) menu_page();
    else {
        switch (u->page) {
        case PAGE_CLOCK: clock_page(); break;
        case PAGE_MARKET: market_page(); break;
        case PAGE_WATCH: watch_page(); break;
        case PAGE_SETTINGS: settings_page(); break;
        case PAGE_DETAIL: detail_page(); break;
        }
    }
    apply_layout();
    u->scroll_restore = true;
    refresh_visible();
    lv_obj_update_layout(u->frame);
    if (u->page != PAGE_WATCH || u->menu) lv_obj_scroll_to_y(w->body, u->menu ? u->menu_scroll : u->scroll[u->page], LV_ANIM_OFF);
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
    if (a >= A_STOCK && a < A_STOCK + (int)u->w.row_count) show_security(&u->w.rows[a - A_STOCK].security);
    else if (a >= A_CHOICE && a < A_CHOICE + 6) select_option(a - A_CHOICE);
    else if (a >= A_MENU && a <= A_MENU + M_TEST) {
        menu_t m = a - A_MENU;
        sync_config();
        if (mode_allows_menu(m, u->cfg.mode)) open_menu(m);
    } else if (a >= A_PERIOD && a < A_PERIOD + 4) switch_period(a - A_PERIOD);
    else if (a >= A_INDEX && a < A_INDEX + 3) show_security(&dash_indices[a - A_INDEX]);
    else if (a >= A_NAV && a < A_NAV + 4) navigate(a - A_NAV);
    else {
        switch (a) {
        case A_BACK: back(); break;
        case A_REFRESH: case A_CHART: dash_data_refresh(); notify("更新中"); break;
        case A_SETUP: dash_network_setup(); notify("正在启动热点"); break;
        case A_MARKET: navigate(PAGE_MARKET); break;
        case A_PAIR: open_menu(M_PAIR); break;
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
    return !u->menu && (u->page == PAGE_DETAIL || u->page == PAGE_MARKET) &&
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
    if (u->gesture == TOUCH_VERTICAL) lv_obj_scroll_to_y(u->w.body, u->start_scroll - dy, LV_ANIM_OFF);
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
            } else u->tap_action = A_NAV + ((u->page + (dx < 0 ? 1 : 3)) % 4);
        }
    }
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
    u->wake_edge = on && u->cfg.mode != MODE_FIXED;
    u->awake = on;
    u->active_tick = u->release_tick = lv_tick_get();
    subscription();
    screen_power();
    if (on) {
        u->refresh_due = true;
        if (u->menu != M_FIRST_SETUP) dash_data_refresh();
    }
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
        else navigate((u->page + 1) % 4);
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
        if (p <= PAGE_WATCH && p != u->page) { u->auto_home = false; navigate(p); return; }
    }
    /* Rotation preserves the LVGL tree, including chart period and scroll. */
    apply_layout();
}

static void sync_config(void)
{
    dash_config_get(&u->fresh);
    if (u->fresh.revision == u->cfg.revision) return;
    remember_scroll();
    bool preview = u->menu == M_CONFIRM;
    bool unavailable = !mode_allows_menu(u->menu, u->fresh.mode);
    if (u->cfg.mode != u->fresh.mode) u->may_map = false;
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
    if (u->menu == M_PAIR || u->menu == M_FIRST_SETUP) apply_layout();
    else render_page();
    if (unavailable) notify("模式已更新");
    screen_power();
}

static void timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (u->tap_action) { int a = u->tap_action; u->tap_action = 0; activate(a); }
    input_t ev;
    while (take_input(&ev)) board_event(ev);
    if (!u->awake) return;
    if (u->block_touch) {
        lv_indev_t *touch = board_display_get_touch();
        if ((!touch || lv_indev_get_state(touch) == LV_INDEV_STATE_RELEASED) && lv_tick_elaps(u->active_tick) > 200) u->block_touch = false;
    }
    if (u->touched) return;
    if (u->menu != M_FIRST_SETUP && u->cfg.sleep_sec &&
        lv_tick_elaps(u->active_tick) >= 1000U * u->cfg.sleep_sec) { set_power(false); return; }
    if (u->menu == M_CONFIRM && lv_tick_elaps(u->preview_tick) >= 10000) { open_menu(M_NONE); notify("已恢复方向"); }
    apply_edge();
    if (!u->refresh_due && (lv_tick_elaps(u->refresh_tick) < 650 || lv_tick_elaps(u->release_tick) < 400)) return;
    u->refresh_due = false;
    u->refresh_tick = lv_tick_get();
    dash_network_status(&u->net);
    sync_config();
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
    u = state;
    dash_config_get(&u->cfg);
    dash_network_status(&u->net);
    u->awake = u->auto_home = true;
    u->active_tick = lv_tick_get();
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
    u->surface = box(u->screen, 0, 0, 480, 480, BG, A_NONE);
    lv_obj_set_style_bg_opa(u->surface, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(u->surface, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_add_event_cb(u->surface, pointer_event, LV_EVENT_ALL, NULL);
    dash_board_orientation(u->edge);
    /* The panel starts dark. Submit the first page before raising brightness. */
    lv_refr_now(display);
    screen_power();
    esp_lv_adapter_unlock();
    return ESP_OK;
}
