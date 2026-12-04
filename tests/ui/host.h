#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dashboard.h"
#include "lvgl.h"

LV_FONT_DECLARE(dash_font);
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(2); \
} } while (0)

extern uint16_t frame[480][480];
extern unsigned flushes;
extern bool host_ui_parked;
extern uint64_t flushed_pixels, measured_pixels;
void host_measure_region(lv_area_t area);
void host_use_panel_strips(void);
double host_monotonic_ms(void);
extern time_t host_now;
extern lv_obj_t *screen;
void host_init(void);
void pump(unsigned ms);
void touch(int x, int y, lv_indev_state_t state);
void tap(int x, int y);
void swipe(int x, int y, int to_x, int to_y);
void key(board_action_t action);
void orient(key_edge_t edge);
void snapshot(const char *dir, const char *name);
void tap_label(const char *text);
void tap_action(const char *title);
lv_obj_t *find_action(lv_obj_t *root, const char *title);
lv_obj_t *action_of(lv_obj_t *o);
lv_obj_t *scroll_body(lv_obj_t *o);
lv_area_t bounds(lv_obj_t *o);
lv_area_t reveal(lv_obj_t *o);
bool any(const char *text);
lv_obj_t *find_label(lv_obj_t *o, const char *needle);
lv_obj_t *find_class(lv_obj_t *o, const lv_obj_class_t *type);
