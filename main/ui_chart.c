#include "ui_chart.h"

#include "src/misc/cache/instance/lv_image_cache.h"
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"

/* Rasterize once per changed data product. Scrolling a chart or moving the
 * cursor then costs one image blit instead of hundreds of LVGL draw tasks. */
LV_FONT_DECLARE(dash_caption_font);
enum { W = D_CHART_PLOT_W, H = D_CHART_PLOT_H, WINDOW = 60, GRID = D_RULE,
       TEXT = D_FG, MUTED = D_MUTED, GOLD = D_AMBER, RED = D_RED,
       GREEN = D_GREEN, BLUE = D_BLUE, VIOLET = D_VIOLET };
static const char *const periods[] = {"分时", "日K", "周K", "月K"};
static const unsigned windows[] = {5, 10, 20};
static const unsigned ma_colors[] = {GOLD, BLUE, VIOLET};

struct ui_chart {
    chart_t snapshot, incoming;
    security_t security;
    chart_period_t period;
    lv_color_t paper;
    lv_image_dsc_t image;
    lv_obj_t *plot, *title, *date, *caption, *left, *mid, *right, *legend[3], *cost_tag, *vx, *hy;
    uint16_t pixels[W * H];
    int16_t xs[DASH_POINTS_MAX], ys[DASH_POINTS_MAX];
    double ma[3][WINDOW], vwap[DASH_POINTS_MAX], lo, hi, previous, cost_price;
    size_t first, valid_points;
    bool market_index, green_up, after_hours, has_vwap;
    int probe;
};

static void label_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text)) lv_label_set_text(label, text);
}

static lv_obj_t *text_at(lv_obj_t *parent, int x, int y, int width, unsigned color,
                         lv_text_align_t align)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_size(label, width, 27);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(label, align, 0);
    return label;
}

static lv_obj_t *block(lv_obj_t *parent, int x, int y, int w, int h, unsigned color)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return o;
}

ui_chart_t *ui_chart_create(void)
{
    ui_chart_t *c = heap_caps_calloc(1, sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (c) {
        c->image.header = (lv_image_header_t){.magic = LV_IMAGE_HEADER_MAGIC,
            .cf = LV_COLOR_FORMAT_RGB565, .w = W, .h = H, .stride = W * 2};
        c->image.data_size = sizeof(c->pixels);
        c->image.data = (const uint8_t *)c->pixels;
    }
    return c;
}

void ui_chart_destroy(ui_chart_t *c)
{
    heap_caps_free(c);
}

static uint16_t rgb(unsigned hex)
{
    return ((hex >> 8) & 0xf800) | ((hex >> 5) & 0x07e0) | ((hex >> 3) & 0x001f);
}

static void raster_line(ui_chart_t *c, int x, int y, int x2, int y2,
                        uint16_t from, uint16_t to, int last_from, int first_to)
{
    int dx = abs(x2 - x), dy = -abs(y2 - y);
    int sx = x < x2 ? 1 : -1, sy = y < y2 ? 1 : -1, err = dx + dy;
    for (int step = 0; ; ++step) {
        if ((unsigned)x < W && (unsigned)y < H) {
            c->pixels[y * W + x] = step <= last_from ? from : step >= first_to ? to : rgb(TEXT);
        }
        if (x == x2 && y == y2) break;
        int twice = 2 * err;
        if (twice >= dy) { err += dy; x += sx; }
        if (twice <= dx) { err += dx; y += sy; }
    }
}

static void line(ui_chart_t *c, int x, int y, int x2, int y2, uint16_t color)
{
    raster_line(c, x, y, x2, y2, color, color, -1, 0);
}

static uint16_t trade_color(const ui_chart_t *c, double price)
{
    if (price > c->previous) return rgb(c->green_up ? GREEN : RED);
    if (price < c->previous) return rgb(c->green_up ? RED : GREEN);
    return rgb(TEXT);  /* Flat, or no matching previous close (NAN). */
}

static void trade_line(ui_chart_t *c, size_t start, size_t end)
{
    int x = c->xs[start], y = c->ys[start], x2 = c->xs[end], y2 = c->ys[end];
    double p = c->snapshot.points[start].close, p2 = c->snapshot.points[end].close;
    uint16_t from = trade_color(c, p), to = trade_color(c, p2);
    if (from == to) {
        line(c, x, y, x2, y2, from);
        return;
    }
    /* Keep the original Bresenham path. Crossing time comes from the prices,
     * including when both endpoints round to the same screen row. */
    int steps = LV_MAX(abs(x2 - x), abs(y2 - y));
    double crossing = (c->previous - p) / (p2 - p) * steps;
    raster_line(c, x, y, x2, y2, from, to, (int)ceil(crossing) - 1, (int)floor(crossing) + 1);
}

static bool price_ok(double p) { return isfinite(p) && p > 0; }

static bool cost_in_range(const ui_chart_t *c)
{
    return c->valid_points && price_ok(c->cost_price) && c->cost_price >= c->lo && c->cost_price <= c->hi;
}

static bool candle_ok(const chart_point_t *p)
{
    return price_ok(p->low) && price_ok(p->high) && price_ok(p->open) && price_ok(p->close) &&
           p->low <= fmin(p->open, p->close) && p->high >= fmax(p->open, p->close);
}

static int intraday_minute(const char *s)
{
    int h = 0, m = 0;
    if (strlen(s) == 5 && s[2] == ':') {
        if (sscanf(s, "%2d:%2d", &h, &m) != 2) return -1;
    } else if (strlen(s) != 4 || sscanf(s, "%2d%2d", &h, &m) != 2) return -1;
    return h >= 0 && h < 24 && m >= 0 && m < 60 ? h * 60 + m : -1;
}

/* 11:30 and 13:00 share a boundary. A separate strip is reserved for
 * post-auction observations and is never joined to the auction curve. */
static int slot(int minute)
{
    if (minute >= 570 && minute <= 690) return minute - 570;
    if (minute >= 780 && minute <= 900) return 120 + minute - 780;
    if (minute > 900 && minute <= 930) return 244 + minute - 900;
    return -1;
}

static int y_value(const ui_chart_t *c, double price)
{
    double scale = (price - c->lo) / (c->hi - c->lo);
    return (H - 3) - (int)lround(fmin(1, fmax(0, scale)) * (H - 5));
}

static void range(ui_chart_t *c, double v)
{
    if (price_ok(v)) { c->lo = fmin(c->lo, v); c->hi = fmax(c->hi, v); }
}

static double average(const chart_t *s, size_t i, unsigned window)
{
    if (i + 1 < window) return NAN;
    double sum = 0;
    for (unsigned j = 0; j < window; j++) {
        if (!candle_ok(&s->points[i - j])) return NAN;
        sum += s->points[i - j].close;
    }
    return sum / window;
}

static void render(ui_chart_t *c)
{
    const chart_t *s = &c->snapshot;
    bool minute = c->period == PERIOD_MINUTE;
    c->lo = INFINITY;
    c->hi = -INFINITY;
    c->valid_points = 0;
    c->after_hours = false;
    c->has_vwap = false;
    bool supports_vwap = c->security.kind == ASSET_STOCK || c->security.kind == ASSET_ETF;
    c->first = (!minute && s->count > WINDOW) ? s->count - WINDOW : 0;
    for (size_t i = c->first; i < s->count; i++) {
        const chart_point_t *p = &s->points[i];
        c->xs[i] = -1;
        if (minute) {
            int m = intraday_minute(p->stamp);
            if (slot(m) < 0 || !price_ok(p->close)) continue;
            c->after_hours |= m > 900;
            range(c, p->close);
            c->vwap[i] = supports_vwap && price_ok(p->amount) && price_ok(p->volume) ? p->amount / p->volume : NAN;
            if (price_ok(c->vwap[i])) { range(c, c->vwap[i]); c->has_vwap = true; }
        } else {
            if (!candle_ok(p)) continue;
            range(c, p->high);
            range(c, p->low);
            for (int n = 0; n < 3; n++) {
                c->ma[n][i - c->first] = average(s, i, windows[n]);
                range(c, c->ma[n][i - c->first]);
            }
        }
        c->xs[i] = 0;
        c->valid_points++;
    }
    if (minute) range(c, c->previous);
    if (c->hi == c->lo) {
        double pad = fmax(0.001, c->hi * 0.001);
        c->hi += pad;
        c->lo -= pad;
    }
    uint16_t bg = lv_color_to_u16(c->paper);
    for (size_t i = 0; i < W * H; i++) c->pixels[i] = bg;
    for (int y = 2; y < H; y += (H - 5) / 2) line(c, 0, y, W - 1, y, rgb(GRID));
    if (minute && price_ok(c->previous)) {
        int y = y_value(c, c->previous);
        for (int x = 0; x < W - 4; x += 8) line(c, x, y, x + 3, y, rgb(MUTED));
    }
    bool shade_index = minute && c->market_index;
    uint16_t wash[H];
    if (shade_index) {
        lv_color_t cyan = lv_color_hex(D_CYAN);
        for (int y = 0; y < H; ++y)
            wash[y] = lv_color_to_u16(lv_color_mix(cyan, c->paper, (lv_opa_t)(6 + 45 * (H - 1 - y) / (H - 1))));
    }
    int span = c->after_hours ? 274 : 240;
    int last_minute = -10;
    if (c->after_hours) line(c, 242 * (W - 1) / span, 0, 242 * (W - 1) / span, H - 1, rgb(GRID));
    for (size_t i = c->first; i < s->count; i++) {
        if (c->xs[i] < 0) continue;
        const chart_point_t *p = &s->points[i];
        int y = c->ys[i] = y_value(c, p->close);
        if (minute) {
            int m = intraday_minute(p->stamp);
            int x = c->xs[i] = slot(m) * (W - 1) / span;
            bool join = i && c->xs[i - 1] >= 0 && m == last_minute + 1 && m != 901;
            size_t start = join ? i - 1 : i;
            int x0 = c->xs[start], y0 = c->ys[start];
            if (price_ok(c->vwap[i])) {
                int avg_y = y_value(c, c->vwap[i]);
                if (join && price_ok(c->vwap[start]))
                    line(c, x0, y_value(c, c->vwap[start]), x, avg_y, rgb(GOLD));
                else line(c, x, avg_y, x, avg_y, rgb(GOLD));
            }
            if (shade_index) {
                for (int col = x0; col <= x; ++col) {
                    int top = x > x0 ? y0 + (y - y0) * (col - x0) / (x - x0) : y;
                    for (int row = top + 1; row < H; ++row) {
                        uint16_t *pixel = &c->pixels[row * W + col];
                        if (*pixel == bg) *pixel = wash[row];
                    }
                }
                line(c, x0, y0, x, y, rgb(D_CYAN));
                line(c, x0, y0 + 1, x, y + 1, rgb(D_CYAN));
            } else trade_line(c, start, i);
            last_minute = m;
        } else {
            int n = (int)(s->count - c->first), j = (int)(i - c->first);
            int x = c->xs[i] = (2 * j + 1) * W / (2 * n);
            int open_y = y_value(c, p->open);
            int half = LV_MIN(4, LV_MAX(1, (W / n - 2) / 2));
            unsigned color = p->close == p->open ? MUTED :
                             ((p->close > p->open) == c->green_up ? GREEN : RED);
            line(c, x, y_value(c, p->high), x, y_value(c, p->low), rgb(color));
            for (int dx = -half; dx <= half; dx++) line(c, x + dx, open_y, x + dx, y, rgb(color));
        }
    }
    if (!minute) {
        for (int n = 0; n < 3; n++) {
            for (size_t i = c->first + 1; i < s->count; i++) {
                size_t j = i - c->first;
                if (c->xs[i] < 0 || c->xs[i - 1] < 0 || !isfinite(c->ma[n][j]) || !isfinite(c->ma[n][j-1])) continue;
                line(c, c->xs[i-1], y_value(c, c->ma[n][j-1]), c->xs[i],
                     y_value(c, c->ma[n][j]), rgb(ma_colors[n]));
            }
        }
    }
    if (cost_in_range(c)) {
        int cy = y_value(c, c->cost_price);
        for (int x = 0; x < W; x += 7) line(c, x, cy, LV_MIN(x + 3, W - 1), cy, rgb(BLUE));
    }
    lv_image_cache_drop(&c->image);
    lv_obj_invalidate(c->plot);
}

/* Date may be compact in the minute response and ISO in the K response. */
static int date_number(const char *s)
{
    size_t len = strlen(s);
    if (len != 8 && (len != 10 || s[4] != '-' || s[7] != '-')) return 0;
    int date = 0;
    for (size_t i = 0; i < len; ++i) {
        if (len == 10 && (i == 4 || i == 7)) continue;
        if (!isdigit((unsigned char)s[i])) return 0;
        date = date * 10 + s[i] - '0';
    }
    return date;
}

static int cn_date(time_t t, struct tm *tm)
{
    if (t < 1577836800) return 0;
    t += 8 * 3600;
    if (!gmtime_r(&t, tm)) return 0;
    return (tm->tm_year + 1900) * 10000 + (tm->tm_mon + 1) * 100 + tm->tm_mday;
}

static bool ongoing(ui_chart_t *c, const char *last, time_t now)
{
    struct tm tm;
    int today = cn_date(now, &tm), bar = date_number(last);
    if (!today || !bar) return false;
    time_t midnight = now - (tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec);
    int days_left = 0;
    if (c->period == PERIOD_DAY && bar != today) return false;
    if (c->period == PERIOD_WEEK) {
        int weekday = (tm.tm_wday + 6) % 7;
        days_left = 6 - weekday;
        struct tm bound;
        if (bar < cn_date(midnight - weekday * 86400, &bound) ||
            bar > cn_date(midnight + days_left * 86400, &bound)) return false;
    } else if (c->period == PERIOD_MONTH) {
        if (bar / 100 != today / 100) return false;
        days_left = 31 - tm.tm_mday;
    }
    const char *stage = dash_market_stage(now);
    if (stage && ((strstr(stage, "竞价") && !strstr(stage, "竞价收盘")) || strstr(stage, "午间") ||
                  strstr(stage, "开市前") || strstr(stage, "盘后交易") || strstr(stage, "固定价格"))) return true;
    /* A weekly/monthly bar remains live overnight if that interval still has
     * a scheduled trading session. The market layer owns the holiday calendar. */
    for (int i = 1; i <= days_left; i++) {
        time_t sample = midnight + i * 86400 + 10 * 3600;
        struct tm next;
        if (c->period == PERIOD_MONTH && cn_date(sample, &next) / 100 != today / 100) break;
        if (!strcmp(dash_market_stage(sample), "连续竞价")) return true;
    }
    return false;
}

static void visibility(lv_obj_t *o, bool show)
{
    if (show) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static void describe(ui_chart_t *c)
{
    const chart_t *s = &c->snapshot;
    char a[120], b[100];
    bool minute = c->period == PERIOD_MINUTE;
    bool probing = c->probe >= 0;
    bool candles = !minute && c->valid_points && !probing;
    visibility(c->date, minute && c->valid_points && !probing);
    for (int n = 0; n < 3; n++) visibility(c->legend[n], candles);
    visibility(c->mid, !candles);
    visibility(c->caption, !candles);
    if (!c->valid_points) {
        visibility(c->cost_tag, false);
        label_text(c->title, periods[c->period]);
        label_text(c->mid, ""); label_text(c->left, ""); label_text(c->right, "");
        label_text(c->caption, minute ? "分时暂缺 · 点此重试" : "K线暂缺 · 点此重试");
        return;
    }
    const chart_point_t *first = &s->points[c->first], *last = &s->points[s->count - 1];
    int digits = c->security.kind == ASSET_ETF || c->security.kind == ASSET_BOND ? 3 : 2;
    if (minute) {
        snprintf(a, sizeof(a), "%s分时", !strcmp(c->security.symbol, "sh000001") ? "上证" : (c->security.kind == ASSET_INDEX ? "指数" : ""));
        int d = date_number(s->date);
        char day[24];
        if (d) snprintf(day, sizeof(day), "%04d-%02d-%02d", d / 10000, d / 100 % 100, d % 100);
        label_text(c->date, d ? day : s->date);
        label_text(c->left, "09:30"); label_text(c->mid, "11:30/13:00");
        label_text(c->right, c->after_hours ? "盘后15:30" : "15:00");
        if (price_ok(c->previous)) snprintf(b, sizeof(b), "昨收虚线 %.*f", digits, c->previous);
        else snprintf(b, sizeof(b), "价格区间 %.*f ~ %.*f", digits, c->lo, digits, c->hi);
        if (c->has_vwap) {
            size_t len = strlen(b);
            snprintf(b + len, sizeof(b) - len, " · 黄线均价");
        }
    } else {
        snprintf(a, sizeof(a), "%s · %s%s", periods[c->period], c->security.kind == ASSET_INDEX ? "指数" :
                 (s->adjusted ? "前复权" : "不复权"), ongoing(c, last->stamp, time(NULL)) ? " · 进行中" : "");
        label_text(c->left, first->stamp); label_text(c->mid, ""); label_text(c->right, last->stamp);
        size_t j = s->count - c->first - 1;
        for (int n = 0; n < 3; n++) {
            char val[48];
            if (c->xs[s->count - 1] >= 0 && isfinite(c->ma[n][j]))
                snprintf(val, sizeof(val), "MA%u %.*f", windows[n], digits, c->ma[n][j]);
            else snprintf(val, sizeof(val), "MA%u —", windows[n]);
            label_text(c->legend[n], val);
        }
        b[0] = 0;
    }
    if (probing) {
        const chart_point_t *p = &s->points[c->probe];
        if (minute) {
            int m = intraday_minute(p->stamp);
            snprintf(a, sizeof(a), "%s  %02d:%02d%s", s->date, m / 60, m % 60, m > 900 ? " 盘后" : "");
            snprintf(b, sizeof(b), "%s %.*f", c->security.kind == ASSET_INDEX ? "点位" : "价格", digits, p->close);
            if (price_ok(c->vwap[c->probe])) {
                size_t len = strlen(b);
                snprintf(b + len, sizeof(b) - len, "   均价 %.*f", digits, c->vwap[c->probe]);
            }
        } else {
            snprintf(a, sizeof(a), "%s   开 %.*f   收 %.*f", p->stamp, digits, p->open, digits, p->close);
            snprintf(b, sizeof(b), "高 %.*f     低 %.*f", digits, p->high, digits, p->low);
        }
    }
    label_text(c->title, a);
    label_text(c->caption, b);
    bool show_cost = !probing && cost_in_range(c);
    visibility(c->cost_tag, show_cost);
    if (show_cost) {
        int cy = y_value(c, c->cost_price);
        int ty = D_CHART_PLOT_Y + (cy > D_FONT_CAPTION_LINE ? cy - D_FONT_CAPTION_LINE - 1 : cy + 2);
        if (lv_obj_get_y(c->cost_tag) != ty) lv_obj_set_y(c->cost_tag, ty);
        char cbuf[32];
        snprintf(cbuf, sizeof(cbuf), "成本 %.*f", digits, c->cost_price);
        label_text(c->cost_tag, cbuf);
    }
}

void ui_chart_mount(ui_chart_t *c, lv_obj_t *parent, int y,
                    const security_t *security, chart_period_t period, page_t page)
{
    c->security = *security;
    c->market_index = page == PAGE_MARKET && security->kind == ASSET_INDEX;
    c->paper = lv_obj_get_style_bg_color(parent, 0);
    lv_obj_t *card = block(parent, 0, y, W + 24, UI_CHART_HEIGHT, lv_color_to_u32(c->paper));
    lv_obj_set_style_radius(card, 10, 0);
    c->title = text_at(card, D_CHART_PLOT_X, 3, W, TEXT, LV_TEXT_ALIGN_LEFT);
    c->date = text_at(card, W - 120, 7, 132, MUTED, LV_TEXT_ALIGN_RIGHT);
    c->plot = lv_image_create(card);
    lv_obj_set_pos(c->plot, D_CHART_PLOT_X, D_CHART_PLOT_Y);
    lv_image_set_src(c->plot, &c->image);
    c->cost_tag = text_at(card, D_CHART_PLOT_X + 4, D_CHART_PLOT_Y + 2, LV_SIZE_CONTENT, BLUE, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_bg_color(c->cost_tag, c->paper, 0);
    lv_obj_set_style_bg_opa(c->cost_tag, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(c->cost_tag, &dash_caption_font, 0);
    lv_obj_set_height(c->cost_tag, D_FONT_CAPTION_LINE);
    visibility(c->cost_tag, false);
    c->vx = block(card, D_CHART_PLOT_X, D_CHART_PLOT_Y, 1, H, TEXT);
    c->hy = block(card, D_CHART_PLOT_X, D_CHART_PLOT_Y, W, 1, TEXT);
    visibility(c->vx, false); visibility(c->hy, false);
    c->left = text_at(card, 12, 137, 128, MUTED, LV_TEXT_ALIGN_LEFT);
    c->mid = text_at(card, 131, 137, 162, MUTED, LV_TEXT_ALIGN_CENTER);
    c->right = text_at(card, 280, 137, 132, MUTED, LV_TEXT_ALIGN_RIGHT);
    c->caption = text_at(card, 12, 164, W, MUTED, LV_TEXT_ALIGN_LEFT);
    lv_obj_t *small[] = {c->date, c->left, c->mid, c->right, c->caption};
    for (size_t i = 0; i < sizeof(small) / sizeof(small[0]); ++i)
        lv_obj_set_style_text_font(small[i], &dash_caption_font, 0);
    for (int n = 0; n < 3; n++) c->legend[n] = text_at(card, 10 + n * 136, 164, 136, ma_colors[n], LV_TEXT_ALIGN_LEFT);
    ui_chart_set_period(c, period);
}

void ui_chart_set_period(ui_chart_t *c, chart_period_t period)
{
    c->period = period;
    c->snapshot.count = 0;
    c->snapshot.symbol[0] = 0;
    c->valid_points = 0;
    c->previous = NAN;
    c->cost_price = NAN;
    c->probe = -1;
    visibility(c->vx, false); visibility(c->hy, false); visibility(c->cost_tag, false);
    render(c);
    describe(c);
}

time_t ui_chart_fetched(const ui_chart_t *c)
{
    return c->snapshot.count ? c->snapshot.fetched : 0;
}

void ui_chart_refresh(ui_chart_t *c, const quote_t *q, bool green_up, double cost_price)
{
    if (!price_ok(cost_price)) cost_price = NAN;
    bool changed = isfinite(cost_price) != isfinite(c->cost_price) || (isfinite(cost_price) && cost_price != c->cost_price);
    c->cost_price = cost_price;
    if (c->probe >= 0) {
        if (changed) render(c);  /* Keep the probed series frozen while removing a masked cost line. */
        return;
    }
    chart_t *s = &c->incoming;
    if (dash_chart_get(c->security.symbol, c->period, s) && s->count <= DASH_POINTS_MAX &&
        s->count && s->period == c->period && !strcmp(s->symbol, c->security.symbol)) {
        size_t bytes = offsetof(chart_t, points) + s->count * sizeof(chart_point_t);
        if (memcmp(s, &c->snapshot, bytes)) {
            memcpy(&c->snapshot, s, bytes);
            changed = true;
        }
    }
    double previous = NAN;
    struct tm tm;
    if (c->period == PERIOD_MINUTE && q && price_ok(q->previous) && !strcmp(q->symbol, c->snapshot.symbol)) {
        int date = cn_date(q->asof, &tm);
        if (date && date == date_number(c->snapshot.date)) previous = q->previous;
    }
    if (isfinite(previous) != isfinite(c->previous) || (isfinite(previous) && previous != c->previous) ||
        c->green_up != green_up) changed = true;
    c->previous = previous;
    c->green_up = green_up;
    if (changed) render(c);
    describe(c);
}

bool ui_chart_contains(ui_chart_t *c, const lv_point_t *p)
{
    lv_area_t a;
    lv_obj_get_coords(c->plot, &a);
    return p->x >= a.x1 && p->x <= a.x2 && p->y >= a.y1 && p->y <= a.y2;
}

bool ui_chart_probe(ui_chart_t *c, int screen_x)
{
    if (!c->valid_points) return false;
    lv_area_t a;
    lv_obj_get_coords(c->plot, &a);
    int best = -1, distance = INT_MAX;
    for (size_t i = c->first; i < c->snapshot.count; i++) {
        int d = abs(a.x1 + c->xs[i] - screen_x);
        if (c->xs[i] >= 0 && d < distance) { distance = d; best = (int)i; }
    }
    if (best < 0) return false;
    if (c->probe != best) {
        c->probe = best;
        lv_obj_set_x(c->vx, D_CHART_PLOT_X + c->xs[best]);
        lv_obj_set_y(c->hy, D_CHART_PLOT_Y + c->ys[best]);
        visibility(c->vx, true); visibility(c->hy, true);
        describe(c);
    }
    return true;
}

void ui_chart_release(ui_chart_t *c)
{
    if (c->probe < 0) return;
    c->probe = -1;
    visibility(c->vx, false); visibility(c->hy, false);
    describe(c);
}
