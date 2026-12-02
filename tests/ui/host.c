#include "host.h"
#include "board_display.h"

uint16_t frame[480][480];
unsigned flushes;
lv_obj_t *screen;
static lv_color16_t draw[480 * 40];
static lv_indev_t *pointer;
static lv_point_t point;
static lv_indev_state_t state = LV_INDEV_STATE_RELEASED;

lv_indev_t *board_display_get_touch(void) { return pointer; }
time_t host_time(time_t *out) {
    const time_t now = 1796176800; /* 2026-12-02 10:00 in Shanghai */
    if (out) *out = now;
    return now;
}
static void flush(lv_display_t *display, const lv_area_t *a, uint8_t *buf) {
    CHECK(a->x1 >= 0 && a->y1 >= 0 && a->x2 < 480 && a->y2 < 480);
    int width = lv_area_get_width(a);
    unsigned stride = lv_draw_buf_width_to_stride(width, LV_COLOR_FORMAT_RGB565);
    for (int y = a->y1; y <= a->y2; ++y, buf += stride)
        memcpy(&frame[y][a->x1], buf, width * sizeof(uint16_t));
    ++flushes;
    lv_display_flush_ready(display);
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
void pump(unsigned ms) {
    for (unsigned i = 0; i < ms; i += 5) {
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
void tap_label(const char *text) {
    lv_obj_t *label = find_label(screen, text);
    CHECK(label);
    lv_area_t a;
    lv_obj_get_coords(label, &a);
    int x = (a.x1 + a.x2) / 2, y = (a.y1 + a.y2) / 2;
    CHECK(x >= 0 && x < 480 && y >= 0 && y < 480);
    tap(x, y);
}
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
