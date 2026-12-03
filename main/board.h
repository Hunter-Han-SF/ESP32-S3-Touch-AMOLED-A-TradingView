#pragma once

#include <stdbool.h>

typedef struct {
    bool usb, battery, charging;
    int percent; /* 0..100, or -1 when unavailable. */
} board_power_t;

/* Returns whether the latest AXP2101 status read succeeded. Before the first read
 * or after a status read failure, all flags are false and percent is -1.
 * Pass NULL to query validity only. */
bool dash_board_power(board_power_t *out);

/* Called after SNTP has set the system clock. I2C work runs on the board task. */
void dash_board_time_synced(void);
