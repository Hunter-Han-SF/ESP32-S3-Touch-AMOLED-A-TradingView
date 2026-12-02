#include <stdatomic.h>
#include "board_display.h"
#include "board_logic.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"

/* All display, panel, and indev fields below belong to the LVGL lock. The
 * input task reads only the two atomic epochs. */
static lv_indev_t *touch;
static lv_indev_read_cb_t bsp_read_touch;
static esp_lcd_panel_handle_t panel;
static unsigned applied_turns, requested_turns;
static bool raw_down, suppress_until_up;
static atomic_uint screen_epoch, touch_epoch;

uint32_t board_screen_epoch(void) { return atomic_load(&screen_epoch); }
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

/* BSP 2.0.1 exposes no getter for the panel created by bsp_display_start().
 * Obtain the existing handle from one normal flush via the public adapter API. */
static esp_err_t capture_panel(lv_display_t *disp, esp_lcd_panel_handle_t handle,
                               int x1, int y1, int x2, int y2, const void *pixels, void *ctx)
{
    (void)disp;
    (void)ctx;
    panel = handle;
    return esp_lcd_panel_draw_bitmap(handle, x1, y1, x2, y2, pixels);
}

esp_err_t board_display_attach(void)
{
    /* BSP 2.0.1 narrows esp_err_t to bool in bsp_display_lock(), reversing
     * success and timeout. Use the underlying public lock without narrowing. */
    esp_err_t lock = esp_lv_adapter_lock(1000);
    if (lock != ESP_OK) return lock;
    lv_display_t *disp = lv_display_get_default();
    touch = bsp_display_get_input_dev();
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (disp && touch) {
        const esp_lv_adapter_draw_bitmap_callbacks_t cb = {.custom_draw_bitmap = capture_panel};
        err = esp_lv_adapter_set_draw_bitmap_callbacks(disp, &cb, NULL);
        if (err == ESP_OK) {
            lv_obj_invalidate(lv_screen_active());
            lv_refr_now(disp);
            esp_lv_adapter_set_draw_bitmap_callbacks(disp, NULL, NULL);
            if (!panel) err = ESP_ERR_INVALID_STATE;
        }
        bsp_read_touch = lv_indev_get_read_cb(touch);
        if (bsp_read_touch) lv_indev_set_read_cb(touch, read_touch);
        else err = ESP_ERR_INVALID_STATE;
    }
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
        atomic_fetch_add(&screen_epoch, 1);
        if (on) lv_obj_invalidate(lv_screen_active());
    }
    /* Also blank the OLED if the display-off command or panel lookup failed. */
    err = bsp_display_brightness_set(on ? (brightness > 100 ? 100 : brightness) : 0);
    if (err != ESP_OK) ESP_LOGW("board", "Panel brightness: %s", esp_err_to_name(err));
}
