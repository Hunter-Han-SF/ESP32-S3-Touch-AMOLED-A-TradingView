#pragma once

#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

esp_err_t board_display_start(void);
esp_err_t board_display_attach(void);
lv_indev_t *board_display_get_touch(void);
/* Epochs change at each transition so a complete touch between IMU samples
 * still interrupts dwell. Odd values mean awake / interacting respectively. */
uint32_t board_screen_epoch(void);
uint32_t board_touch_epoch(void);
