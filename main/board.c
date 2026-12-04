#include <stdatomic.h>
#include "board.h"
#include "board_display.h"
#include "board_io.h"
#include "board_logic.h"
#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "hal/gpio_ll.h"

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
static bool pmic_key;
static atomic_bool pwr_key_usable;

static _Atomic(board_park_t) park_state;
static atomic_bool dfs_saver;
static esp_pm_lock_handle_t sleep_lock, render_lock;
static bool sleep_held, render_held;

static uint32_t millis(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static TickType_t wait_ticks(uint32_t ms)
{
    if (ms == UINT32_MAX) return portMAX_DELAY;
    TickType_t ticks = pdMS_TO_TICKS(ms);
    return ms && !ticks ? 1 : ticks;
}

/* After startup, the adapter mutex serializes all operations on these handles. */
static esp_err_t set_pm_lock(esp_pm_lock_handle_t lock, bool *held, bool want)
{
    if (!lock || *held == want) return ESP_OK;
    esp_err_t err = want ? esp_pm_lock_acquire(lock) : esp_pm_lock_release(lock);
    if (err == ESP_OK) *held = want;
    else ESP_LOGW("board", "PM lock %s: %s", want ? "acquire" : "release", esp_err_to_name(err));
    return err;
}

static esp_err_t configure_dfs(bool saver)
{
    const esp_pm_config_t cfg = {
        .max_freq_mhz = 240, .min_freq_mhz = saver ? 80 : 240,
#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
        .light_sleep_enable = saver && sleep_lock,
#endif
    };
    esp_err_t err = esp_pm_configure(&cfg);
    if (err == ESP_OK) atomic_store(&dfs_saver, saver);
    else ESP_LOGW("board", "CPU power policy: %s", esp_err_to_name(err));
    return err;
}

void board_pm_init(void)
{
#if CONFIG_PM_ENABLE
    if (render_lock) return;
    esp_pm_lock_handle_t draw = NULL;
    esp_err_t err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "dash_draw", &draw);
    if (err == ESP_OK) err = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "dash_awake", &sleep_lock);
    if (err == ESP_OK) err = set_pm_lock(sleep_lock, &sleep_held, true);
    if (err == ESP_OK) err = configure_dfs(false);
    if (err == ESP_OK) {
        render_lock = draw;
        return;
    }
    ESP_LOGW("board", "Power management setup: %s", esp_err_to_name(err));
    set_pm_lock(sleep_lock, &sleep_held, false);
    if (sleep_lock) esp_pm_lock_delete(sleep_lock);
    if (draw) esp_pm_lock_delete(draw);
    sleep_lock = NULL;
#endif
}

void board_render_boost(bool active)
{
    set_pm_lock(render_lock, &render_held, active);
}

static bool saver_policy(power_save_mode_t mode, board_park_t *target)
{
    board_power_t p;
    bool valid = dash_board_power(&p);
    bool saver = board_power_saver_active(mode, valid, &p);
    *target = board_park_target(saver, board_screen_epoch(), atomic_load(&pwr_key_usable), valid, &p);
    return saver;
}

void dash_board_ui_idle(void)
{
    if (atomic_load(&park_state) != BOARD_UI_RUNNING) return;
    board_park_t target;
    saver_policy(dash_power_save_mode(), &target);
    if (target == BOARD_UI_RUNNING) return;
    /* The adapter stops its tick and acknowledges immediately on its own worker. */
    if (esp_lv_adapter_pause(0) != ESP_OK) return;
    atomic_store(&park_state, target);
    if (target == BOARD_PARKED_BATTERY) set_pm_lock(sleep_lock, &sleep_held, false);
}

void dash_board_ui_resume(void)
{
    if (atomic_load(&park_state) == BOARD_UI_RUNNING) return;
    if (set_pm_lock(sleep_lock, &sleep_held, true) != ESP_OK) configure_dfs(false);
    /* A failed resume remains due on the independent board task, even on battery. */
    atomic_store(&park_state, esp_lv_adapter_resume() == ESP_OK ? BOARD_UI_RUNNING : BOARD_RESUME_PENDING);
}

static bool needs_resume(board_park_t target)
{
    board_park_t parked = atomic_load(&park_state);
    return parked != BOARD_UI_RUNNING && parked != target;
}

static bool update_policy(power_save_mode_t mode)
{
    board_park_t target;
    bool saver = saver_policy(mode, &target);
    if ((needs_resume(target) || (render_lock && saver != atomic_load(&dfs_saver))) && esp_lv_adapter_lock(10) == ESP_OK) {
        /* A PWR event or a phone edit can win the lock first. Recheck both. */
        saver = saver_policy(dash_power_save_mode(), &target);
        if (needs_resume(target)) dash_board_ui_resume();
        if (render_lock && saver != atomic_load(&dfs_saver)) configure_dfs(saver);
        esp_lv_adapter_unlock();
    }
    return saver;
}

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
    static bool ack_pending;
    uint8_t status;
    esp_err_t err = board_read(pmic, PMIC_IRQ_STATUS2, &status, 1);
    if (err != ESP_OK) { atomic_store(&pwr_key_usable, false); return; }
    /* Deliver an observed press once even if its W1C acknowledgement needs a retry. */
    bool pressed = (status & PMIC_KEY_SHORT) != 0, fresh = pressed && !ack_pending;
    if (pressed) err = board_write(pmic, PMIC_IRQ_STATUS2, PMIC_KEY_SHORT);
    ack_pending = err != ESP_OK;
    atomic_store(&pwr_key_usable, !ack_pending);
    if (fresh && board_screen_epoch() != 0) dash_ui_input(INPUT_POWER, EDGE_TOP);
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

/* CTRL7 was initialized with only aEN set. A failed write leaves the hardware
 * state unknown, so a change of policy always gets a fresh attempt. */
static bool accelerometer_running(bool want, uint32_t now)
{
    static int applied = 1;
    static bool wanted = true;
    static uint32_t retry;
    if (want != wanted) { wanted = want; retry = now; }
    if (applied != (int)want && !board_due_in(now, retry)) {
        esp_err_t err = board_write(imu, IMU_CTRL7, want ? 1 : 0);
        if (err != ESP_OK && applied != -1) ESP_LOGW("board", "IMU power: %s", esp_err_to_name(err));
        applied = err == ESP_OK ? (int)want : -1;
        retry = now + 2000;
    }
    return applied == 1;
}

static float accel_g(const uint8_t *le)
{
    return (int16_t)((uint16_t)le[1] << 8 | le[0]) / 8192.0f;
}

static void poll_orientation(board_pose_t *pose, uint32_t screen, uint32_t touch, uint32_t now)
{
    uint8_t status, axes[6];
    if (board_read(imu, IMU_STATUS0, &status, 1) != ESP_OK) {
        board_pose_interrupt(pose);
        return;
    }
    if (!(status & 1)) return;
    if (board_read(imu, IMU_AX_L, axes, sizeof(axes)) != ESP_OK) {
        board_pose_interrupt(pose);
        return;
    }
    key_edge_t edge;
    if (board_pose_sample(pose, now, accel_g(axes), accel_g(axes + 2), accel_g(axes + 4), &edge)) {
        if (touch == board_touch_epoch() && screen == board_screen_epoch()) dash_ui_input(INPUT_EDGE, edge);
        else pose->confirmed_valid = false;
    }
}

enum { NEXT_KEY, BOOT_KEY, KEY_COUNT, KEY_SYNC = KEY_COUNT, KEY_POLL_MS = 10 };
static const gpio_num_t pins[KEY_COUNT] = {GPIO_NUM_18, GPIO_NUM_0};
static const board_action_t taps[KEY_COUNT] = {INPUT_NEXT, INPUT_BACK}, holds[KEY_COUNT] = {INPUT_HOME, INPUT_REFRESH};

typedef struct { int64_t us; uint32_t epoch; uint8_t index; bool down; } gpio_edge_t;
static QueueHandle_t key_queue;
static atomic_bool key_overrun[KEY_COUNT];
static board_key_stream_t key_streams[KEY_COUNT]; /* Single owner, independent of board I2C. */
static unsigned fallback_pins = (1U << KEY_COUNT) - 1;
static bool gpio_keys;
#ifdef ASHARE_DEVICE_TEST
static atomic_bool virtual_next_down;
#endif

static bool key_down(unsigned i)
{
#ifdef ASHARE_DEVICE_TEST
    if (i == NEXT_KEY && atomic_load(&virtual_next_down)) return true;
#endif
    return gpio_get_level(pins[i]) == 0;
}

static void IRAM_ATTR on_gpio_edge(void *arg)
{
    uint32_t epoch = board_screen_epoch();
    if (!(epoch & 1)) return;
    gpio_num_t pin = (gpio_num_t)(uintptr_t)arg;
    unsigned i = pin == GPIO_NUM_18 ? NEXT_KEY : BOOT_KEY;
    gpio_edge_t edge = {.us = esp_timer_get_time(), .epoch = epoch, .index = i,
                        .down = gpio_ll_get_level(&GPIO, pin) == 0};
    BaseType_t wake = pdFALSE;
    if (xQueueSendFromISR(key_queue, &edge, &wake) != pdTRUE) atomic_store_explicit(&key_overrun[i], true, memory_order_relaxed);
    if (wake) portYIELD_FROM_ISR();
}

#ifdef ASHARE_DEVICE_TEST
void board_test_io18_edge(bool down)
{
    if (atomic_exchange(&virtual_next_down, down) == down || !key_queue) return;
    gpio_edge_t edge = {.us = esp_timer_get_time(), .epoch = board_screen_epoch(), .index = NEXT_KEY, .down = down};
    xQueueSend(key_queue, &edge, portMAX_DELAY);
}
#endif

static void deliver_key(unsigned i, board_key_event_t ev, uint32_t epoch)
{
    if (ev == BOARD_KEY_IDLE || !(epoch & 1) || epoch != board_screen_epoch()) return;
    if (esp_lv_adapter_lock(-1) != ESP_OK) return;
    /* A slow frame can finish a PWR transition while the key waits for the lock. */
    if (epoch == board_screen_epoch()) dash_ui_input(ev == BOARD_KEY_LONG ? holds[i] : taps[i], EDGE_TOP);
    esp_lv_adapter_unlock();
}

static void handle_edge(const gpio_edge_t *e)
{
    if (e->index >= KEY_COUNT || atomic_load(&key_overrun[e->index])) return;
    board_key_event_t ev = board_key_input_edge(&key_streams[e->index], e->down, (uint32_t)(e->us / 1000),
                                                e->epoch, board_screen_epoch());
    deliver_key(e->index, ev, e->epoch);
}

/* With working IRQs an untouched keyboard has no deadline. Only failed pins
 * need the 10 ms fallback, and only while the screen is awake. */
static uint32_t service_keys(uint32_t now)
{
    uint32_t epoch = board_screen_epoch(), wait = UINT32_MAX;
    for (unsigned i = 0; i < KEY_COUNT; ++i) {
        board_key_stream_t *s = &key_streams[i];
        bool fallback = (fallback_pins & (1U << i)) != 0;
        if (atomic_exchange(&key_overrun[i], false) || (fallback && s->epoch != epoch)) {
            board_key_sync(&s->key, key_down(i), now);
            s->epoch = epoch;
        }
        /* An IRQ pin's first timestamped edge establishes its new epoch. */
        if (!(epoch & 1) || s->epoch != epoch) continue;
        bool down = s->key.raw;
        if (fallback) {
            down = key_down(i);
            if (wait > KEY_POLL_MS) wait = KEY_POLL_MS;
        }
        deliver_key(i, board_key_sample(&s->key, down, now), epoch);
        uint32_t due = board_key_due_in(&s->key, now);
        if (due < wait) wait = due;
    }
    return wait;
}

static void key_worker(void *arg)
{
    (void)arg;
    esp_err_t err = gpio_install_isr_service(0); /* The touch driver can already own this service. */
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
        for (unsigned i = 0; i < KEY_COUNT; ++i) {
            if (gpio_set_intr_type(pins[i], GPIO_INTR_ANYEDGE) == ESP_OK &&
                gpio_isr_handler_add(pins[i], on_gpio_edge, (void *)(uintptr_t)pins[i]) == ESP_OK)
                fallback_pins &= ~(1U << i);
        }
    }
    if (fallback_pins) ESP_LOGW("board", "Polling GPIO keys with unavailable interrupts (mask %#x)", fallback_pins);
    gpio_edge_t edge;
    for (;;) {
        uint32_t now = millis();
        /* Replay queued edges before advancing their debounce clocks to now. */
        if (xQueueReceive(key_queue, &edge, 0) == pdTRUE) {
            handle_edge(&edge);
            continue;
        }
        uint32_t wait = service_keys(now);
        if (xQueueReceive(key_queue, &edge, wait_ticks(wait)) == pdTRUE) handle_edge(&edge);
    }
}

static void start_keys(void)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << GPIO_NUM_18) | (1ULL << GPIO_NUM_0),
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE, .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_keys = gpio_config(&cfg) == ESP_OK;
    if (!gpio_keys) { ESP_LOGW("board", "IO18/BOOT unavailable"); return; }
    key_queue = xQueueCreate(32, sizeof(gpio_edge_t));
    if (key_queue && xTaskCreate(key_worker, "dash_keys", 3072, NULL, 5, NULL) == pdPASS) return;
    if (key_queue) vQueueDelete(key_queue);
    key_queue = NULL;
    ESP_LOGW("board", "Sampling GPIO keys from board worker");
}

static void board_poll(void *arg)
{
    (void)arg;
    orientation_mode_t mode = MODE_FIXED;
    power_save_mode_t power_mode = POWER_SAVE_AUTO;
    board_pose_t pose = {0};
    uint32_t screen = 0, touch = 0;
    uint32_t next_imu = millis(), next_pwr = next_imu, next_status = next_imu, next_config = next_imu;
    for (;;) {
        uint32_t now = millis();
        if (pmic_key && !board_due_in(now, next_pwr)) {
            next_pwr = now + 60;
            poll_pwr_key();
        }
        if (!board_due_in(now, next_status)) {
            next_status = now + 2000;
            if (pmic) poll_power();
            board_rtc_poll(rtc, now);
        }
        uint32_t epoch = board_screen_epoch();
        if (screen != epoch) {
            screen = epoch;
            pose = (board_pose_t){0};
            next_imu = next_config = now;
            if (key_queue) {
                const gpio_edge_t sync = {.index = KEY_SYNC};
                xQueueSend(key_queue, &sync, 0); /* A full queue already has a runnable reader. */
            }
        }
        if (!board_due_in(now, next_config)) {
            next_config = now + 250;
            power_mode = dash_power_save_mode();
            if (imu && (screen & 1)) {
                orientation_mode_t saved = dash_orientation_mode();
                if (mode != saved) { mode = saved; pose = (board_pose_t){0}; next_imu = now; }
            }
        }
        bool saver = update_policy(power_mode);
        bool tracking = (screen & 1) && mode != MODE_FIXED;
        bool sampling = imu && accelerometer_running(!saver || !screen || tracking, now);
        uint32_t touch_epoch = board_touch_epoch();
        if (touch_epoch != touch) {
            touch = touch_epoch;
            board_pose_interrupt(&pose);
            next_imu = now;
        }
        bool track = sampling && tracking && !(touch & 1);
        if (track && !board_due_in(now, next_imu)) {
            poll_orientation(&pose, screen, touch, now);
            next_imu = now + 40;
        }
        now = millis(); /* I2C/GUI contention counts against the next deadline. */
        uint32_t wait = board_due_in(now, next_status);
        uint32_t config = board_due_in(now, next_config);
        if (config < wait) wait = config;
        if (pmic_key && board_due_in(now, next_pwr) < wait) wait = board_due_in(now, next_pwr);
        if (track && board_due_in(now, next_imu) < wait) wait = board_due_in(now, next_imu);
        if (gpio_keys && !key_queue) {
            uint32_t keys = service_keys(now);
            if (keys < wait) wait = keys;
        }
        vTaskDelay(wait_ticks(wait));
    }
}

esp_err_t dash_board_start(void)
{
    if (poll_task) return ESP_OK;
    static bool devices_configured;
    if (!devices_configured) {
        esp_err_t err = board_display_attach();
        if (err != ESP_OK) ESP_LOGW("board", "Display input setup: %s", esp_err_to_name(err));
        start_keys();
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
