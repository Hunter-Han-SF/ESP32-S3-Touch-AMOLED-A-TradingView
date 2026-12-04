#pragma once

#include "dashboard.h"

typedef struct {
    bool usb, battery, charging;
    int percent; /* 0..100, or -1 when unavailable. */
} board_power_t;

static inline bool board_power_saver_active(power_save_mode_t mode, bool valid, const board_power_t *p)
{
    return mode == POWER_SAVE_ON || (mode == POWER_SAVE_AUTO && valid && p && p->battery && !p->usb);
}

/* Initialize PM before the display starts sending render events. */
void board_pm_init(void);
/* All three calls run with the adapter mutex held. Only the LVGL worker parks itself,
 * after the panel-off transition. A separate task can resume it to service PWR. */
void dash_board_ui_idle(void);
void dash_board_ui_resume(void);
void board_render_boost(bool active);

#ifdef ASHARE_DEVICE_TEST
/* Task-context virtual GPIO18 level change, with the physical key's debounce timing. */
void board_test_io18_edge(bool down);
#endif

/* Returns whether the latest AXP2101 status read succeeded. Before the first read
 * or after a status read failure, all flags are false and percent is -1.
 * Pass NULL to query validity only. */
bool dash_board_power(board_power_t *out);

/* Called after SNTP has set the system clock. I2C work runs on the board task. */
void dash_board_time_synced(void);
