#include <stdatomic.h>
#include <string.h>
#include "board.h"
#include "board_display.h"
#include "board_logic.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_co5300.h"
#include "esp_log.h"
#include "esp_memory_utils.h"

enum {
    STRIP_ROWS = 20,
    STRIP_BYTES = BSP_LCD_H_RES * STRIP_ROWS * (BSP_LCD_BITS_PER_PIXEL / 8),
};
_Static_assert(BSP_LCD_BITS_PER_PIXEL == 16 && LV_COLOR_DEPTH == 16, "RGB565 required");
_Static_assert((BSP_LCD_H_RES | BSP_LCD_V_RES | STRIP_ROWS) % 2 == 0, "CO5300 needs pixel pairs");

/* Display, panel and indev state belongs to the LVGL lock. Input sampling
 * reads the epochs, including screen_epoch from the GPIO ISR. */
static lv_indev_t *touch;
static lv_indev_read_cb_t bsp_read_touch;
static esp_lcd_panel_handle_t panel;
static int applied_brightness = -1;
static unsigned applied_turns, requested_turns;
static bool raw_down, suppress_until_up;
static DRAM_ATTR _Atomic uint32_t screen_epoch;
static atomic_uint touch_epoch;

uint32_t IRAM_ATTR board_screen_epoch(void) { return atomic_load(&screen_epoch); }
uint32_t board_touch_epoch(void) { return atomic_load(&touch_epoch); }

static void apply_orientation(void)
{
    /* BSP boot MADCTL 0xA0. Advancing the image clockwise through 90-degree
     * steps gives 0x00, 0x60, 0xC0. Touch uses the same applied_turns below. */
    static const bsp_display_rotation_t panel_rotation[] = {
        BSP_DISPLAY_ROTATE_270, BSP_DISPLAY_ROTATE_0, BSP_DISPLAY_ROTATE_90, BSP_DISPLAY_ROTATE_180,
    };
    if (requested_turns == applied_turns) return;
    esp_err_t err = bsp_display_rotation_set(panel_rotation[requested_turns]);
    if (err == ESP_OK) {
        applied_turns = requested_turns;
        lv_obj_invalidate(lv_screen_active());
    } else {
        requested_turns = applied_turns;
        ESP_LOGW("board", "Panel rotation: %s", esp_err_to_name(err));
    }
}

static void read_touch(lv_indev_t *indev, lv_indev_data_t *data)
{
    bsp_read_touch(indev, data);
    raw_down = data->state == LV_INDEV_STATE_PRESSED;
    bool was_busy = (board_touch_epoch() & 1) != 0;
    bool busy = raw_down || lv_indev_get_scroll_obj(indev) != NULL;
    if (busy != was_busy) atomic_fetch_add(&touch_epoch, 1);
    if (!raw_down) suppress_until_up = false;
    if (!(board_screen_epoch() & 1) || suppress_until_up) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    /* Let LVGL process the release in its old coordinates before rotating. */
    if (!busy && !was_busy) apply_orientation();
    /* The BSP supplies x/y_max=480 to a driver that mirrors as max-raw.
     * A raw zero can consequently produce 480 at the edge of a 480px panel. */
    if (data->point.x == BSP_LCD_H_RES) data->point.x = BSP_LCD_H_RES - 1;
    if (data->point.y == BSP_LCD_V_RES) data->point.y = BSP_LCD_V_RES - 1;
    board_touch_rotate(applied_turns, BSP_LCD_H_RES - 1, &data->point.x, &data->point.y);
}

/* LVGL clips to the screen before rounding and also calls this when fitting
 * rows into a partial buffer. Preserve the BSP's inclusive 2 x 2 windows. */
static void round_panel_area(lv_area_t *area, void *ctx)
{
    (void)ctx;
    area->x1 &= ~1;
    area->y1 &= ~1;
    area->x2 |= 1;
    area->y2 |= 1;
}

static void render_event(lv_event_t *event)
{
    board_render_boost(lv_event_get_code(event) == LV_EVENT_RENDER_START);
}

static esp_err_t draw_dma_strip(lv_display_t *disp, esp_lcd_panel_handle_t handle,
                                int x1, int y1, int x2, int y2, const void *pixels, void *dma_strip)
{
    (void)disp;
    ESP_RETURN_ON_FALSE(x1 >= 0 && x1 < x2 && x2 <= BSP_LCD_H_RES &&
                        y1 >= 0 && y1 < y2 && y2 <= BSP_LCD_V_RES &&
                        ((x1 | y1 | x2 | y2) & 1) == 0, ESP_ERR_INVALID_ARG, "board",
                        "Invalid LCD window (%d,%d)-(%d,%d)", x1, y1, x2, y2);
    size_t bytes = (size_t)(x2 - x1) * (y2 - y1) * sizeof(uint16_t);
    ESP_RETURN_ON_FALSE(pixels && bytes <= STRIP_BYTES && (bytes & 3U) == 0, ESP_ERR_INVALID_ARG,
                        "board", "Invalid LCD strip %p (%zu B)", pixels, bytes);
    /* The adapter has packed the rows and swapped RGB565 to panel byte order.
     * LVGL's double-buffered partial flush waits for the previous color-done
     * callback before reaching this copy. That ISR acknowledges this transfer too. */
    memcpy(dma_strip, pixels, bytes);
    return esp_lcd_panel_draw_bitmap(handle, x1, y1, x2, y2, dma_strip);
}

#ifdef ASHARE_LCD_80MHZ
esp_err_t ashare_bsp_new_panel_io_spi(esp_lcd_spi_bus_handle_t bus, const esp_lcd_panel_io_spi_config_t *config,
                                      esp_lcd_panel_io_handle_t *ret_io)
{
    if (config && bus == BSP_LCD_SPI_NUM && config->cs_gpio_num == BSP_LCD_CS && config->flags.quad_mode) {
        esp_lcd_panel_io_spi_config_t trial = *config;
        trial.pclk_hz = 80000000;
        ESP_LOGI("board", "QSPI LCD test clock %u MHz", trial.pclk_hz / 1000000U);
        return esp_lcd_new_panel_io_spi(bus, &trial, ret_io);
    }
    return esp_lcd_new_panel_io_spi(bus, config, ret_io);
}
#endif

static esp_err_t set_brightness(uint8_t percent)
{
    if (percent == applied_brightness) return ESP_OK;
    /* BSP 2.0.1 discards tx_param errors. The CO5300 API returns the result. */
    esp_err_t err = esp_lcd_panel_co5300_set_brightness(panel, percent);
    applied_brightness = err == ESP_OK ? percent : -1;
    return err;
}

esp_err_t board_display_start(void)
{
    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.tick_period_ms = 10;
    const bsp_display_config_t panel_cfg = {.max_transfer_sz = STRIP_BYTES};
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_touch_handle_t touch_hw = NULL;
    void *dma_strip = NULL;
    size_t spi_limit = 0;
    esp_err_t ret = esp_lv_adapter_init(&adapter_cfg);
    if (ret != ESP_OK) return ret;

    /* BSP 2.0.1 hardcodes two 50-row PSRAM buffers in its high-level start. */
    ESP_GOTO_ON_ERROR(bsp_display_new(&panel_cfg, &panel, &io), fail, "board", "LCD panel init failed");
    /* Keep the panel dark until the application has rendered its first frame. */
    ESP_GOTO_ON_ERROR(set_brightness(0), fail, "board", "LCD brightness init failed");
    ESP_GOTO_ON_ERROR(spi_bus_get_max_transaction_len(BSP_LCD_SPI_NUM, &spi_limit), fail, "board", "LCD SPI limit unavailable");
    ESP_GOTO_ON_FALSE(spi_limit >= STRIP_BYTES, ESP_ERR_INVALID_SIZE, fail, "board", "LCD strip exceeds SPI limit");
    dma_strip = spi_bus_dma_memory_alloc(BSP_LCD_SPI_NUM, STRIP_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_GOTO_ON_FALSE(dma_strip, ESP_ERR_NO_MEM, fail, "board", "Cannot allocate %d B of LCD DMA staging", STRIP_BYTES);
    ESP_GOTO_ON_FALSE(esp_ptr_dma_capable(dma_strip) && ((uintptr_t)dma_strip & 3U) == 0,
                      ESP_ERR_INVALID_STATE, fail, "board", "Invalid LCD DMA staging address %p", dma_strip);

    esp_lv_adapter_display_config_t disp_cfg = ESP_LV_ADAPTER_DISPLAY_SPI_WITH_PSRAM_DEFAULT_CONFIG(
        panel, io, BSP_LCD_H_RES, BSP_LCD_V_RES, ESP_LV_ADAPTER_ROTATE_0);
    disp_cfg.profile.buffer_height = STRIP_ROWS;
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    ESP_GOTO_ON_FALSE(disp, ESP_ERR_NO_MEM, fail, "board", "LCD display registration failed");
    ESP_GOTO_ON_FALSE(lv_display_is_double_buffered(disp) && lv_display_get_draw_buf_size(disp) == STRIP_BYTES &&
                      esp_ptr_external_ram(lv_display_get_buf_active(disp)->data),
                      ESP_ERR_INVALID_STATE, fail, "board", "Unexpected LVGL PSRAM draw buffers");
    ESP_GOTO_ON_ERROR(esp_lv_adapter_set_area_rounder_cb(disp, round_panel_area, NULL), fail, "board", "LCD rounder setup failed");
    const esp_lv_adapter_draw_bitmap_callbacks_t draw = {.custom_draw_bitmap = draw_dma_strip};
    ESP_GOTO_ON_ERROR(esp_lv_adapter_set_draw_bitmap_callbacks(disp, &draw, dma_strip), fail, "board", "LCD draw setup failed");
    lv_display_add_event_cb(disp, render_event, LV_EVENT_RENDER_START, NULL);
    lv_display_add_event_cb(disp, render_event, LV_EVENT_RENDER_READY, NULL);

    const bsp_display_cfg_t touch_board_cfg = {.touch_flags = {.swap_xy = 1, .mirror_y = 1}};
    ESP_GOTO_ON_ERROR(bsp_touch_new(&touch_board_cfg, &touch_hw), fail, "board", "Touch init failed");
    const esp_lv_adapter_touch_config_t touch_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, touch_hw);
    touch = esp_lv_adapter_register_touch(&touch_cfg);
    ESP_GOTO_ON_FALSE(touch, ESP_ERR_NO_MEM, fail, "board", "Touch registration failed");
    ESP_GOTO_ON_ERROR(esp_lv_adapter_start(), fail, "board", "LVGL task startup failed");
    ESP_LOGI("board", "LVGL draw buffers 2 x %d B in PSRAM, LCD DMA staging 1 x %d B in internal RAM, "
             "%d full-width rows, SPI limit %zu B, largest free internal DMA block %zu B",
             STRIP_BYTES, STRIP_BYTES, STRIP_ROWS, spi_limit, heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    return ESP_OK;

fail:
    esp_lv_adapter_deinit();
    touch = NULL;
    applied_brightness = -1;
    if (touch_hw) {
        esp_lcd_panel_io_handle_t touch_io = touch_hw->io;
        esp_lcd_touch_del(touch_hw);
        esp_lcd_panel_io_del(touch_io);
    }
    if (panel) {
        esp_lcd_panel_disp_on_off(panel, false);
        esp_lcd_panel_del(panel);
        panel = NULL;
    }
    if (io) {
        esp_lcd_panel_io_del(io);
        spi_bus_free(BSP_LCD_SPI_NUM);
    }
    heap_caps_free(dma_strip);
    return ret;
}

lv_indev_t *board_display_get_touch(void) { return touch; }

esp_err_t board_display_attach(void)
{
    esp_err_t err = esp_lv_adapter_lock(1000);
    if (err != ESP_OK) return err;
    if (touch && !bsp_read_touch) {
        bsp_read_touch = lv_indev_get_read_cb(touch);
        if (bsp_read_touch) lv_indev_set_read_cb(touch, read_touch);
    }
    err = bsp_read_touch ? ESP_OK : ESP_ERR_INVALID_STATE;
    esp_lv_adapter_unlock();
    return err;
}

void dash_board_orientation(key_edge_t edge)
{
    if ((unsigned)edge > EDGE_BOTTOM || !bsp_read_touch) return;
    requested_turns = board_image_turns(edge);
    if (!(board_touch_epoch() & 1)) apply_orientation();
}

void dash_board_screen(bool on, uint8_t brightness)
{
    bool awake = (board_screen_epoch() & 1) != 0;
    esp_err_t err = ESP_OK;
    if (on != awake) {
        if (touch) {
            suppress_until_up = true;
            lv_indev_reset(touch, NULL);
            if (raw_down) lv_indev_wait_release(touch);
        }
        if (panel) err = esp_lcd_panel_disp_on_off(panel, on);
        if (err != ESP_OK) {
            ESP_LOGW("board", "Panel power: %s", esp_err_to_name(err));
        }
        applied_brightness = -1; /* Reapply across every panel power transition. */
        atomic_fetch_add(&screen_epoch, 1);
        if (on) lv_obj_invalidate(lv_screen_active());
    }
    /* Zero brightness also blanks the OLED if the display-off command failed. */
    err = set_brightness(on ? (brightness > 100 ? 100 : brightness) : 0);
    if (err != ESP_OK) ESP_LOGW("board", "Panel brightness: %s", esp_err_to_name(err));
}
