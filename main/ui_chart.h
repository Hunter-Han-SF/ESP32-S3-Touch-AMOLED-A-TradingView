#pragma once

#include "dashboard.h"
#include "ui_design.h"
#include "lvgl.h"

/* One retained plot for the visible page. The chart snapshots and RGB565 pixels
 * live in PSRAM. Only the LVGL task calls these functions. */
typedef struct ui_chart ui_chart_t;
#define UI_CHART_HEIGHT D_CHART_H
ui_chart_t *ui_chart_create(void);
void ui_chart_destroy(ui_chart_t *chart);
void ui_chart_mount(ui_chart_t *chart, lv_obj_t *parent, int y,
                    const security_t *security, chart_period_t period, page_t page);
/* Pass NAN for an unheld or masked position. A cost overlay never changes the chart scale. */
void ui_chart_refresh(ui_chart_t *chart, const quote_t *quote, bool green_up, double cost_price);
time_t ui_chart_fetched(const ui_chart_t *chart);
void ui_chart_set_period(ui_chart_t *chart, chart_period_t period);
bool ui_chart_contains(ui_chart_t *chart, const lv_point_t *point);
bool ui_chart_probe(ui_chart_t *chart, int screen_x);
void ui_chart_release(ui_chart_t *chart);
