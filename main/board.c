#include <stdatomic.h>
#include "board.h"
#include "board_display.h"
#include "board_io.h"
#include "board_logic.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* AXP2101Constants.h / XPowersParams.hpp and QMI8658Constants.h /
 * SensorQMI8658.hpp in the official board examples. Addresses are seven bit. */
enum {
    PMIC_ADDR = 0x34, PMIC_STATUS = 0x00, PMIC_ID = 0x03, PMIC_ID_VALUE = 0x4a,
    PMIC_IRQ_ENABLE2 = 0x41, PMIC_IRQ_STATUS2 = 0x49, PMIC_KEY_SHORT = 1 << 3,
    PMIC_BAT_PERCENT = 0xa4,
    IMU_ADDR = 0x6b, IMU_ID = 0x00, IMU_ID_VALUE = 5, IMU_CTRL1 = 2, IMU_CTRL2 = 3,
    IMU_CTRL7 = 8, IMU_STATUS0 = 0x2e, IMU_AX_L = 0x35, RTC_ADDR = 0x51,
};
enum {
    POWER_VALID = 1, POWER_USB = 2, POWER_BATTERY = 4, POWER_CHARGING = 8,
    POWER_PERCENT_SHIFT = 4, /* Upper bits hold percent + 1. Zero means unavailable. */
};
static i2c_master_dev_handle_t pmic, imu, rtc;
static atomic_uint power_snapshot;
static TaskHandle_t poll_task;
static esp_timer_handle_t key_timer;
static bool gpio_keys, pmic_key;

static uint32_t millis(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static i2c_master_dev_handle_t attach_identified(i2c_master_bus_handle_t bus, uint8_t addr,
                                                  uint8_t id_reg, uint8_t expected)
{
    i2c_master_dev_handle_t dev = NULL;
    uint8_t id;
    if (board_attach(bus, addr, &dev) != ESP_OK) return NULL;
    if (board_read(dev, id_reg, &id, 1) == ESP_OK && id == expected) return dev;
    i2c_master_bus_rm_device(dev);
    return NULL;
}

static bool enable_pwr_key(void)
{
    uint8_t enabled;
    return pmic && board_read(pmic, PMIC_IRQ_ENABLE2, &enabled, 1) == ESP_OK &&
           board_write(pmic, PMIC_IRQ_STATUS2, PMIC_KEY_SHORT) == ESP_OK &&
           board_write(pmic, PMIC_IRQ_ENABLE2, enabled | PMIC_KEY_SHORT) == ESP_OK;
}

static void poll_pwr_key(void)
{
    uint8_t status;
    /* W1C only the short-press bit. Long press remains under PMIC control. */
    if (board_read(pmic, PMIC_IRQ_STATUS2, &status, 1) == ESP_OK && (status & PMIC_KEY_SHORT) &&
        board_write(pmic, PMIC_IRQ_STATUS2, PMIC_KEY_SHORT) == ESP_OK) {
        if (board_screen_epoch() != 0) dash_ui_input(INPUT_POWER, EDGE_TOP);
    }
}

static void poll_power(void)
{
    uint8_t status[2];
    unsigned snapshot = 0;
    if (board_read(pmic, PMIC_STATUS, status, sizeof(status)) == ESP_OK) {
        snapshot = POWER_VALID;
        if ((status[0] & (1 << 5)) && !(status[1] & (1 << 3))) snapshot |= POWER_USB;
        if (status[0] & (1 << 3)) {
            snapshot |= POWER_BATTERY;
            if ((status[1] >> 5) == 1) snapshot |= POWER_CHARGING;
            uint8_t percent;
            if (board_read(pmic, PMIC_BAT_PERCENT, &percent, 1) == ESP_OK && percent <= 100) {
                snapshot |= ((unsigned)percent + 1u) << POWER_PERCENT_SHIFT;
            }
        }
    }
    atomic_store(&power_snapshot, snapshot);
}

bool dash_board_power(board_power_t *out)
{
    const unsigned snapshot = atomic_load(&power_snapshot);
    if (out) {
        *out = (board_power_t){
            .usb = (snapshot & POWER_USB) != 0,
            .battery = (snapshot & POWER_BATTERY) != 0,
            .charging = (snapshot & POWER_CHARGING) != 0,
            .percent = (int)(snapshot >> POWER_PERCENT_SHIFT) - 1,
        };
    }
    return (snapshot & POWER_VALID) != 0;
}

static bool enable_accelerometer(void)
{
    /* CTRL1.ADDR_AI enables little-endian register bursts. CTRL2.aFS=1 and
     * aODR=8 select +/-4 g and 31.25 Hz. Enable just the accelerometer. */
    return imu && board_write(imu, IMU_CTRL7, 0) == ESP_OK &&
           board_write(imu, IMU_CTRL1, 1 << 6) == ESP_OK &&
           board_write(imu, IMU_CTRL2, (1 << 4) | 8) == ESP_OK &&
           board_write(imu, IMU_CTRL7, 1) == ESP_OK;
}

static float accel_g(const uint8_t *le)
{
    return (int16_t)((uint16_t)le[1] << 8 | le[0]) / 8192.0f;
}

static void poll_orientation(orientation_mode_t mode, uint32_t now)
{
    static board_pose_t pose;
    static uint32_t last_screen, last_touch;
    static orientation_mode_t last_mode = MODE_FIXED;
    uint32_t screen = board_screen_epoch(), touch = board_touch_epoch();
    if (screen != last_screen || mode != last_mode) {
        pose = (board_pose_t){0};
        last_screen = screen;
        last_mode = mode;
    }
    if (touch != last_touch) {
        board_pose_interrupt(&pose);
        last_touch = touch;
    }
    if (!(screen & 1) || (touch & 1) || mode == MODE_FIXED) return;
    uint8_t status, axes[6];
    if (board_read(imu, IMU_STATUS0, &status, 1) != ESP_OK) {
        board_pose_interrupt(&pose);
        return;
    }
    if (!(status & 1)) return;
    if (board_read(imu, IMU_AX_L, axes, sizeof(axes)) != ESP_OK) {
        board_pose_interrupt(&pose);
        return;
    }
    key_edge_t edge;
    if (board_pose_sample(&pose, now, accel_g(axes), accel_g(axes + 2), accel_g(axes + 4), &edge)) {
        if (touch == board_touch_epoch() && screen == board_screen_epoch()) dash_ui_input(INPUT_EDGE, edge);
        else pose.confirmed_valid = false;
    }
}

static void poll_key(board_key_t *key, gpio_num_t pin, board_action_t tap, board_action_t hold, uint32_t now)
{
    board_key_event_t event = board_key_sample(key, gpio_get_level(pin) == 0, now);
    if (event != BOARD_KEY_IDLE && (board_screen_epoch() & 1)) {
        dash_ui_input(event == BOARD_KEY_LONG ? hold : tap, EDGE_TOP);
    }
}

/* GPIO taps are shorter than a busy I2C/snapshot cycle during network setup.
 * The timer task only samples pins and enqueues actions; it never enters LVGL. */
static void sample_keys(void *arg)
{
    (void)arg;
    static board_key_t next, boot;
    uint32_t now = millis();
    poll_key(&next, GPIO_NUM_18, INPUT_NEXT, INPUT_HOME, now);
    poll_key(&boot, GPIO_NUM_0, INPUT_BACK, INPUT_REFRESH, now);
}

static void board_poll(void *arg)
{
    (void)arg;
    orientation_mode_t mode = MODE_FIXED;
    uint32_t next_imu = millis(), next_pwr = next_imu, next_status = next_imu, next_config = next_imu;
    for (;;) {
        uint32_t now = millis();
        if (gpio_keys && !key_timer) sample_keys(NULL);
        if (pmic_key && (int32_t)(now - next_pwr) >= 0) {
            next_pwr = now + 60;
            poll_pwr_key();
        }
        if (imu && (int32_t)(now - next_config) >= 0) {
            next_config = now + 250;
            mode = dash_orientation_mode();
        }
        if (imu && (int32_t)(now - next_imu) >= 0) {
            next_imu = now + 40;
            poll_orientation(mode, now);
        }
        if ((int32_t)(now - next_status) >= 0) {
            next_status = now + 2000;
            if (pmic) poll_power();
            board_rtc_poll(rtc, now);
        }
        vTaskDelay(pdMS_TO_TICKS(10) ? pdMS_TO_TICKS(10) : 1);
    }
}

esp_err_t dash_board_start(void)
{
    if (poll_task) return ESP_OK;
    static bool devices_configured;
    if (!devices_configured) {
        esp_err_t err = board_display_attach();
        if (err != ESP_OK) ESP_LOGW("board", "Display input setup: %s", esp_err_to_name(err));
        const gpio_config_t keys = {
            .pin_bit_mask = (1ULL << GPIO_NUM_18) | (1ULL << GPIO_NUM_0),
            .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE, .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_keys = gpio_config(&keys) == ESP_OK;
        if (gpio_keys) {
            const esp_timer_create_args_t timer = {.callback = sample_keys, .name = "dash_keys", .skip_unhandled_events = true};
            err = esp_timer_create(&timer, &key_timer);
            if (err == ESP_OK) err = esp_timer_start_periodic(key_timer, 10000);
            if (err != ESP_OK) {
                if (key_timer) esp_timer_delete(key_timer);
                key_timer = NULL;
                ESP_LOGW("board", "Sampling keys from board worker: %s", esp_err_to_name(err));
            }
        } else ESP_LOGW("board", "IO18/BOOT unavailable");
        i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
        pmic = attach_identified(bus, PMIC_ADDR, PMIC_ID, PMIC_ID_VALUE);
        pmic_key = enable_pwr_key();
        if (!pmic_key) ESP_LOGW("board", "AXP2101 short-press unavailable");
        imu = attach_identified(bus, IMU_ADDR, IMU_ID, IMU_ID_VALUE);
        if (!enable_accelerometer()) {
            if (imu) i2c_master_bus_rm_device(imu);
            imu = NULL;
            ESP_LOGW("board", "QMI8658 unavailable; manual orientation remains available");
        }
        if (board_attach(bus, RTC_ADDR, &rtc) == ESP_OK) board_rtc_seed(rtc);
        else ESP_LOGW("board", "PCF85063 unavailable");
        devices_configured = true;
    }
    return xTaskCreate(board_poll, "dash_board", 4096, NULL, 3, &poll_task) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
