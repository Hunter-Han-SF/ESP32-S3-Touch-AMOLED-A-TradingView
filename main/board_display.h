#pragma once

#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef ASHARE_LCD_80MHZ
#include "esp_lcd_io_spi.h"
/* The A/B build routes the Waveshare BSP's panel I/O factory call here. */
esp_err_t ashare_bsp_new_panel_io_spi(esp_lcd_spi_bus_handle_t bus, const esp_lcd_panel_io_spi_config_t *config,
                                      esp_lcd_panel_io_handle_t *ret_io);
#endif

esp_err_t board_display_start(void);
esp_err_t board_display_attach(void);
lv_indev_t *board_display_get_touch(void);
/* Epochs change at each transition so a complete touch between IMU samples
 * still interrupts dwell. Odd values mean awake / interacting respectively. */
uint32_t board_screen_epoch(void);
uint32_t board_touch_epoch(void);
