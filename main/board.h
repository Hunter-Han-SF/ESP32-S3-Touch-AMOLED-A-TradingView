#pragma once

#include <stdbool.h>

/* Snapshot of the most recent successful AXP2101 status read. False means unknown. */
bool dash_board_power(bool *usb, bool *battery, bool *charging);

/* Called after SNTP has set the system clock. I2C work runs on the board task. */
void dash_board_time_synced(void);
