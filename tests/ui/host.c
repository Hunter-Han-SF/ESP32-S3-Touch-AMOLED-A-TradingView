#include "host.h"
#include "board_display.h"
#ifdef _WIN32
#include <windows.h>
#endif

uint16_t frame[480][480];
unsigned flushes;
uint64_t flushed_pixels, measured_pixels;
static lv_area_t measured_area;
static bool measure_region;
lv_obj_t *screen;
static lv_color16_t draw[480 * 40];
static lv_indev_t *pointer;
static lv_point_t point;
static lv_indev_state_t state = LV_INDEV_STATE_RELEASED;

lv_indev_t *board_display_get_touch(void) { return pointer; }
time_t host_now = 1796176800; /* 2026-12-02 10:00 in Shanghai */
time_t host_time(time_t *out) {
    if (out) *out = host_now;
    return host_now;
}
static void flush(lv_display_t *display, const lv_area_t *a, uint8_t *buf) {
    CHECK(a->x1 >= 0 && a->y1 >= 0 && a->x2 < 480 && a->y2 < 480);
    int width = lv_area_get_width(a);
    unsigned stride = lv_draw_buf_width_to_stride(width, LV_COLOR_FORMAT_RGB565);
    for (int y = a->y1; y <= a->y2; ++y, buf += stride)
        memcpy(&frame[y][a->x1], buf, width * sizeof(uint16_t));
    ++flushes;
    flushed_pixels += (uint64_t)width * lv_area_get_height(a);
    if (measure_region) {
        int w = LV_MIN(a->x2, measured_area.x2) - LV_MAX(a->x1, measured_area.x1) + 1;
        int h = LV_MIN(a->y2, measured_area.y2) - LV_MAX(a->y1, measured_area.y1) + 1;
        if (w > 0 && h > 0) measured_pixels += (uint64_t)w * h;
    }
    lv_display_flush_ready(display);
}

void host_measure_region(lv_area_t area) {
    measured_area = area;
    measured_pixels = 0;
    measure_region = true;
}

static void round_depth_area(lv_event_t *e) {
    lv_area_t *area = lv_event_get_param(e);
    area->x1 &= ~1; area->x2 |= 1;
    area->y1 &= ~1; area->y2 |= 1;
}

void host_use_panel_strips(void) {
    /* Use the panel's two twenty-row RGB565 buffers and pixel-pair alignment. */
    lv_display_t *d = lv_display_get_default();
    lv_display_set_buffers(d, draw, draw + 480 * 20, 480 * 20 * sizeof(draw[0]), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_add_event_cb(d, round_depth_area, LV_EVENT_INVALIDATE_AREA, NULL);
}

double host_monotonic_ms(void) {
#ifdef _WIN32
    static LARGE_INTEGER hz;
    LARGE_INTEGER ticks;
    if (!hz.QuadPart) CHECK(QueryPerformanceFrequency(&hz));
    CHECK(QueryPerformanceCounter(&ticks));
    return (double)ticks.QuadPart * 1000.0 / (double)hz.QuadPart;
#else
    struct timespec t;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
#endif
}

static void read_pointer(lv_indev_t *indev, lv_indev_data_t *out) {
    (void)indev;
    out->state = state;
    out->point = point;
}
void host_init(void) {
    lv_init();
    lv_display_t *display = lv_display_create(480, 480);
    CHECK(display);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display, draw, NULL, sizeof(draw), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    screen = lv_screen_active();
    pointer = lv_indev_create();
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(pointer, read_pointer);
}
bool host_ui_parked;

void pump(unsigned ms) {
    for (unsigned i = 0; i < ms; i += 5) {
        if (host_ui_parked) break;
        lv_tick_inc(5);
        lv_timer_handler();
    }
}
lv_obj_t *find_class(lv_obj_t *o, const lv_obj_class_t *type) {
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return NULL;
    if (lv_obj_check_type(o, type)) return o;
    for (unsigned i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *match = find_class(lv_obj_get_child(o, i), type);
        if (match) return match;
    }
    return NULL;
}
lv_obj_t *find_label(lv_obj_t *o, const char *needle) {
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return NULL;
    if (lv_obj_check_type(o, &lv_label_class) && strstr(lv_label_get_text(o), needle)) return o;
    for (unsigned i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *match = find_label(lv_obj_get_child(o, i), needle);
        if (match) return match;
    }
    return NULL;
}
bool any(const char *text) { return find_label(screen, text) != NULL; }
void touch(int x, int y, lv_indev_state_t next) {
    point = (lv_point_t){x, y};
    state = next;
    lv_indev_read(pointer);
    pump(35);
}
void tap(int x, int y) {
    touch(x, y, LV_INDEV_STATE_PRESSED);
    touch(x, y, LV_INDEV_STATE_RELEASED);
    pump(45);
}
void swipe(int x, int y, int to_x, int to_y) {
    touch(x, y, LV_INDEV_STATE_PRESSED);
    touch((x + to_x) / 2, (y + to_y) / 2, LV_INDEV_STATE_PRESSED);
    touch(to_x, to_y, LV_INDEV_STATE_PRESSED);
    touch(to_x, to_y, LV_INDEV_STATE_RELEASED);
}
void key(board_action_t action) { dash_ui_input(action, EDGE_TOP); pump(65); }
void orient(key_edge_t edge) { dash_ui_input(INPUT_EDGE, edge); pump(700); }
lv_area_t bounds(lv_obj_t *o) {
    lv_area_t area;
    CHECK(o);
    lv_obj_get_coords(o, &area);
    return area;
}

lv_obj_t *action_of(lv_obj_t *o) {
    for (; o; o = lv_obj_get_parent(o)) {
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE) && lv_obj_get_user_data(o)) return o;
    }
    return NULL;
}

/* Match the action's title exactly. A setting's value can repeat another title. */
lv_obj_t *find_action(lv_obj_t *root, const char *title) {
    if (lv_obj_has_flag(root, LV_OBJ_FLAG_HIDDEN)) return NULL;
    if (lv_obj_has_flag(root, LV_OBJ_FLAG_CLICKABLE) && lv_obj_get_user_data(root)) {
        lv_obj_t *label = find_class(root, &lv_label_class);
        if (label && !strcmp(lv_label_get_text(label), title)) return root;
    }
    for (unsigned i = 0; i < lv_obj_get_child_count(root); ++i) {
        lv_obj_t *match = find_action(lv_obj_get_child(root, i), title);
        if (match) return match;
    }
    return NULL;
}

lv_obj_t *scroll_body(lv_obj_t *o) {
    for (; o; o = lv_obj_get_parent(o)) {
        if (lv_obj_get_scroll_dir(o) == LV_DIR_VER) return o;
    }
    return NULL;
}

/* The firmware scrolls its body via the pointer capture surface. Exercise that
 * path for clipped controls too, including controls nested in a group panel. */
lv_area_t reveal(lv_obj_t *o) {
    lv_area_t a = bounds(o);
    lv_obj_t *body = scroll_body(o);
    if (body) {
        lv_area_t view = bounds(body);
        int x = (view.x1 + view.x2) / 2;
        int clipped = LV_MAX(view.y1 - a.y1, a.y2 - view.y2);
        while (clipped > 0) {
            bool above = a.y1 < view.y1;
            int step = LV_MIN(lv_area_get_height(&view) - 32, LV_MAX(20, clipped));
            int start = above ? view.y1 + 12 : view.y2 - 12;
            swipe(x, start, x, start + (above ? step : -step));
            CHECK(lv_obj_is_valid(o));
            a = bounds(o);
            int remaining = LV_MAX(view.y1 - a.y1, a.y2 - view.y2);
            CHECK(remaining < clipped);
            clipped = remaining;
        }
    }
    CHECK(lv_obj_area_is_visible(o, &a));
    return a;
}

static void tap_object(lv_obj_t *o, const char *name) {
    if (!o) fprintf(stderr, "Missing touch target '%s'\n", name);
    lv_area_t a = reveal(o);
    tap((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
}

void tap_label(const char *text) { tap_object(find_label(screen, text), text); }
void tap_action(const char *title) { tap_object(find_action(screen, title), title); }
void snapshot(const char *dir, const char *name) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.ppm", dir, name);
    FILE *out = fopen(path, "wb");
    CHECK(out);
    fprintf(out, "P6\n480 480\n255\n");
    for (int y = 0; y < 480; ++y) {
        uint8_t row[480 * 3];
        for (int x = 0; x < 480; ++x) {
            unsigned v = frame[y][x];
            row[3*x] = ((v >> 11) & 31) * 255 / 31;
            row[3*x + 1] = ((v >> 5) & 63) * 255 / 63;
            row[3*x + 2] = (v & 31) * 255 / 31;
        }
        CHECK(fwrite(row, 1, sizeof(row), out) == sizeof(row));
    }
    CHECK(fclose(out) == 0);
}
