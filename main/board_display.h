#pragma once

#include <stdint.h>
#include "esp_err.h"

esp_err_t board_display_attach(void);
/* Epochs change at each transition so a complete touch between IMU samples
 * still interrupts dwell. Odd values mean awake / interacting respectively. */
uint32_t board_screen_epoch(void);
uint32_t board_touch_epoch(void);
