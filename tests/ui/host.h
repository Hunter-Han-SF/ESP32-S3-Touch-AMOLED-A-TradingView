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
bool any(const char *text);
lv_obj_t *find_label(lv_obj_t *o, const char *needle);
lv_obj_t *find_class(lv_obj_t *o, const lv_obj_class_t *type);
