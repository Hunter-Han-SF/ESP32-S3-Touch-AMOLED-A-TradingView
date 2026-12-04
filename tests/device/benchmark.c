/* Standalone ASHARE_DEVICE_BENCH image. All rendering runs on the production LVGL worker. */
#include <stdatomic.h>
#include <stdint.h>
#include "dashboard.h"
#include "ui_design.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "nvs.h"
#include "nvs_flash.h"
#ifdef ASHARE_BENCH_POWER
#include "board_display.h"
static unsigned awake_sample_epoch;
#endif

#define TAG "display_bench"
enum { FRAMES = 10, LAPS = 3, SCROLL_STEPS = 12, STEP_PX = 16, IDLE_MS = 2000, TIMEOUT_MS = 2500 };
static const char *const names[DASH_TOP_PAGES] = {"clock", "market", "watch", "portfolio", "settings"};
static lv_display_t *display;
static int width, height;
static atomic_int view = ATOMIC_VAR_INIT(-1);
static atomic_bool force_dashboard = ATOMIC_VAR_INIT(true);
static atomic_uint flushes, completions, refreshes, errors, pending, first_us, last_us, sampled_done;
static StaticSemaphore_t signal_storage;
static SemaphoreHandle_t sample_done;
static esp_lcd_panel_io_color_trans_done_cb_t real_done;
/* LVGL serializes flushes on this double-buffered SPI display, waiting for the previous
 * color callback before FLUSH_START. Only the 32-bit pending marks cross into the ISR. */
enum { OBSERVED = 1, SAMPLE = 2, FIRST = 4, LAST = 8 };
static unsigned marks;
static bool driver_called;
static struct {
    int target, next_y;
    unsigned refresh_us, strips, pixels;
    bool active, full_width;
} frame = {.target = -1};

typedef struct { unsigned n, total, max; } stats_t;
static void add(stats_t *s, unsigned value)
{
    ++s->n;
    s->total += value;
    if (value > s->max) s->max = value;
}
static unsigned mean(const stats_t *s) { return s->n ? s->total / s->n : 0; }
static unsigned now_us(void) { return (unsigned)esp_timer_get_time(); }

void __real_app_main(void);
void __real_dash_network_status(network_status_t *out);
void __real_dash_data_view(page_t p, const security_t *s, chart_period_t period, bool awake, bool sectors);
esp_err_t __real_nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle);
esp_err_t __real_esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t panel, int x1, int y1, int x2, int y2, const void *px);
esp_err_t __real_esp_lcd_panel_io_register_event_callbacks(esp_lcd_panel_io_handle_t io,
                                                           const esp_lcd_panel_io_callbacks_t *cbs, void *ctx);

esp_err_t __wrap_nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    (void)mode;
    return __real_nvs_open(name, NVS_READONLY, handle);
}

void __wrap_dash_network_status(network_status_t *out)
{
    __real_dash_network_status(out);
    if (atomic_load(&force_dashboard)) out->wifi_configured = true;
}

void __wrap_dash_data_view(page_t p, const security_t *s, chart_period_t period, bool awake, bool sectors)
{
    atomic_store(&view, awake ? (int)p : -1);
    __real_dash_data_view(p, s, period, awake, sectors);
}

esp_err_t __wrap_esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t panel, int x1, int y1, int x2, int y2, const void *px)
{
    if (marks) {
        driver_called = true;
        atomic_store(&pending, marks); /* A short DMA may complete before the real call returns. */
    }
    esp_err_t err = __real_esp_lcd_panel_draw_bitmap(panel, x1, y1, x2, y2, px);
    if (err != ESP_OK) {
        atomic_store(&pending, 0);
        atomic_fetch_add(&errors, 1);
    }
    return err;
}

static bool IRAM_ATTR color_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *event, void *ctx)
{
    unsigned m = atomic_exchange(&pending, 0);
    BaseType_t woken = pdFALSE;
    if (m) {
        atomic_fetch_add(&completions, 1);
        if (m & LAST) atomic_fetch_add(&refreshes, 1);
        if (m & SAMPLE) {
            atomic_fetch_add(&sampled_done, 1);
            if (m & (FIRST | LAST)) {
                unsigned stamp = (unsigned)esp_timer_get_time();
                if (m & FIRST) atomic_store(&first_us, stamp);
                if (m & LAST) {
                    atomic_store(&last_us, stamp);
                    xSemaphoreGiveFromISR(sample_done, &woken);
                }
            }
        }
    }
    bool adapter_woken = real_done(io, event, ctx);
    return adapter_woken || woken == pdTRUE;
}

esp_err_t __wrap_esp_lcd_panel_io_register_event_callbacks(esp_lcd_panel_io_handle_t io,
                                                           const esp_lcd_panel_io_callbacks_t *cbs, void *ctx)
{
    if (!cbs || !cbs->on_color_trans_done) return __real_esp_lcd_panel_io_register_event_callbacks(io, cbs, ctx);
    esp_lcd_panel_io_callbacks_t observed = *cbs;
    real_done = cbs->on_color_trans_done;
    observed.on_color_trans_done = color_done;
    return __real_esp_lcd_panel_io_register_event_callbacks(io, &observed, ctx);
}

static void observe(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_REFR_START) {
        frame.active = frame.target >= 0 && frame.target == atomic_load(&view);
#ifdef ASHARE_BENCH_POWER
        if (awake_sample_epoch && awake_sample_epoch != board_screen_epoch()) frame.active = false;
#endif
        if (frame.active) frame.refresh_us = now_us();
    } else if (code == LV_EVENT_FLUSH_FINISH) {
        if (!driver_called) atomic_fetch_add(&errors, 1); /* Rejected by the production pre-draw checks. */
        marks = 0;
    } else {
        atomic_fetch_add(&flushes, 1);
        driver_called = false;
        bool last = lv_display_flush_is_last(display);
        marks = OBSERVED | (last ? LAST : 0);
        if (!frame.active) return;
        const lv_area_t *a = lv_event_get_param(e);
        marks |= SAMPLE | (frame.strips ? 0 : FIRST);
        ++frame.strips;
        frame.pixels += (unsigned)lv_area_get_size(a);
        if (a->x1 != 0 || a->x2 + 1 != width || a->y1 != frame.next_y) frame.full_width = false;
        frame.next_y = a->y2 + 1;
        if (last) { frame.target = -1; frame.active = false; }
    }
}

static bool arm(page_t p)
{
    if (esp_lv_adapter_lock(TIMEOUT_MS) != ESP_OK) return false;
#ifdef ASHARE_BENCH_POWER
    awake_sample_epoch = 0;
#endif
    frame.target = p;
    frame.active = false;
    frame.full_width = true;
    frame.next_y = frame.strips = frame.pixels = 0;
    (void)xSemaphoreTake(sample_done, 0);
    atomic_store(&first_us, 0);
    atomic_store(&last_us, 0);
    atomic_store(&sampled_done, 0);
    return true; /* Caller issues the operation and releases the LVGL lock. */
}

typedef struct { unsigned first, last, strips; bool full; } sample_t;
static bool finish(unsigned input_us, sample_t *out)
{
    bool signaled = xSemaphoreTake(sample_done, pdMS_TO_TICKS(TIMEOUT_MS)) == pdTRUE;
    if (esp_lv_adapter_lock(TIMEOUT_MS) != ESP_OK) return false;
    unsigned first = atomic_load(&first_us), last = atomic_load(&last_us), done = atomic_load(&sampled_done);
    unsigned start = input_us ? input_us : frame.refresh_us, issued = frame.strips;
    *out = (sample_t){.first = first ? first - start : 0, .last = last ? last - start : 0, .strips = done,
                      .full = frame.full_width && frame.next_y == height && frame.pixels == (unsigned)(width * height)};
    bool ok = signaled && first && last && done == issued && out->first <= out->last && out->last < TIMEOUT_MS * 1000u;
    frame.active = false;
    frame.target = -1;
    esp_lv_adapter_unlock();
    if (!ok) ESP_LOGE(TAG, "incomplete sample flushes=%u done=%u first=%d last=%d", issued, done, !!first, !!last);
    return ok;
}

static bool switch_page(page_t p, board_action_t action, sample_t *s)
{
    if (!arm(p)) return false;
    esp_lv_adapter_unlock();
    unsigned start = now_us(); /* An external input producer also pays any UI lock contention. */
    dash_ui_input(action, EDGE_TOP);
    bool ok = finish(start, s) && atomic_load(&view) == (int)p;
    if (!ok) ESP_LOGE(TAG, "SWITCH target=%s observed=%d", names[p], atomic_load(&view));
    return ok;
}

static bool full_frames(page_t p)
{
    stats_t time = {0}, strips = {0};
    for (int i = 0; i < FRAMES; ++i) {
        if (!arm(p)) return false;
        lv_obj_invalidate(lv_screen_active());
        esp_lv_adapter_unlock();
        sample_t s;
        if (!finish(0, &s) || !s.full) {
            ESP_LOGE(TAG, "FRAME page=%s valid=%d requested=%d", names[p], i, FRAMES);
            return false;
        }
        add(&time, s.last);
        add(&strips, s.strips);
    }
    ESP_LOGI(TAG, "FRAME page=%s n=%u avg_us=%u max_us=%u strips_avg=%u", names[p], time.n, mean(&time), time.max, mean(&strips));
    return true;
}

static lv_obj_t *viewport(lv_obj_t *o)
{
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if (a.x1 == D_BODY_X && a.y1 == D_BODY_Y && lv_area_get_width(&a) == D_BODY_W &&
        lv_area_get_height(&a) == D_BODY_H && lv_obj_get_scroll_y(o) + lv_obj_get_scroll_bottom(o) >= STEP_PX * SCROLL_STEPS / 2) return o;
    for (unsigned i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *found = viewport(lv_obj_get_child(o, (int32_t)i));
        if (found) return found;
    }
    return NULL;
}

static bool scroll_settings(void)
{
    stats_t time = {0}, strips = {0};
    int y = 0;
    for (int i = 0; i < SCROLL_STEPS; ++i) {
        if (!arm(PAGE_SETTINGS)) return false;
        lv_obj_t *body = viewport(lv_screen_active());
        int target = y + (i < SCROLL_STEPS / 2 ? STEP_PX : -STEP_PX);
        bool positioned = body && lv_obj_get_scroll_y(body) == y;
        unsigned start = now_us();
        if (positioned) {
            lv_obj_scroll_to_y(body, target, LV_ANIM_OFF);
            positioned = lv_obj_get_scroll_y(body) == target;
        }
        esp_lv_adapter_unlock();
        sample_t s;
        if (!positioned || !finish(start, &s)) break;
        add(&time, s.last);
        add(&strips, s.strips);
        y = target;
    }
    ESP_LOGI(TAG, "SCROLL page=settings valid=%u requested=%d step_px=%d avg_us=%u max_us=%u strips_avg=%u",
             time.n, SCROLL_STEPS, STEP_PX, mean(&time), time.max, mean(&strips));
    return time.n == SCROLL_STEPS && y == 0;
}

static bool idle(page_t p)
{
    vTaskDelay(pdMS_TO_TICKS(250));
    unsigned frames = atomic_load(&refreshes), strips = atomic_load(&completions), start = now_us();
    vTaskDelay(pdMS_TO_TICKS(IDLE_MS));
    ESP_LOGI(TAG, "IDLE page=%s window_us=%u frames=%u flushes=%u", names[p], now_us() - start,
             atomic_load(&refreshes) - frames, atomic_load(&completions) - strips);
    return atomic_load(&view) == (int)p;
}

static bool pages(void)
{
    stats_t first[DASH_TOP_PAGES] = {0}, complete[DASH_TOP_PAGES] = {0};
    sample_t s;
    /* HOME establishes the same predecessor for the WATCH transition on every boot. */
    if (!switch_page(PAGE_MARKET, INPUT_HOME, &s)) return false;
    for (int lap = 0; lap < LAPS; ++lap) {
        for (unsigned i = 0; i < DASH_TOP_PAGES; ++i) {
            page_t p = (PAGE_WATCH + i) % DASH_TOP_PAGES;
            vTaskDelay(pdMS_TO_TICKS(100));
            if (!switch_page(p, INPUT_NEXT, &s)) return false;
            add(&first[p], s.first);
            add(&complete[p], s.last);
            if (!lap && (!full_frames(p) || !idle(p) || (p == PAGE_SETTINGS && !scroll_settings()))) return false;
        }
    }
    for (int p = 0; p < DASH_TOP_PAGES; ++p)
        ESP_LOGI(TAG, "SWITCH page=%s n=%u first_avg_us=%u first_max_us=%u complete_avg_us=%u complete_max_us=%u",
                 names[p], complete[p].n, mean(&first[p]), first[p].max, mean(&complete[p]), complete[p].max);
    return true;
}

static void heap(const char *phase)
{
    unsigned caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI(TAG, "HEAP phase=%s free=%u largest=%u min_free=%u largest_dma=%u", phase,
             (unsigned)heap_caps_get_free_size(caps), (unsigned)heap_caps_get_largest_free_block(caps),
             (unsigned)heap_caps_get_minimum_free_size(caps), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
}

#ifdef ASHARE_BENCH_POWER
#include "benchmark_power.inc"
#endif

void __wrap_app_main(void)
{
    /* Keep identifying radio, HTTP and provisioning output out of benchmark captures. */
    esp_log_level_set("*", ESP_LOG_ERROR);
    esp_log_level_set("wifi", ESP_LOG_NONE);
    esp_log_level_set("HTTP_CLIENT", ESP_LOG_NONE);
    esp_log_level_set(TAG, ESP_LOG_INFO);
    nvs_handle_t handle;
    if (nvs_flash_init() != ESP_OK || __real_nvs_open("dashboard", NVS_READONLY, &handle) != ESP_OK) {
        ESP_LOGE(TAG, "RESULT FAIL existing dashboard NVS unavailable for read-only run");
        return;
    }
    nvs_close(handle);
    __real_app_main();
    if (esp_lv_adapter_lock(TIMEOUT_MS) != ESP_OK) { ESP_LOGE(TAG, "RESULT FAIL display lock"); return; }
    display = lv_display_get_default();
    if (!display) { esp_lv_adapter_unlock(); ESP_LOGE(TAG, "RESULT FAIL display unavailable"); return; }
    sample_done = xSemaphoreCreateBinaryStatic(&signal_storage);
    width = lv_display_get_horizontal_resolution(display);
    height = lv_display_get_vertical_resolution(display);
    lv_display_add_event_cb(display, observe, LV_EVENT_REFR_START, NULL);
    lv_display_add_event_cb(display, observe, LV_EVENT_FLUSH_START, NULL);
    lv_display_add_event_cb(display, observe, LV_EVENT_FLUSH_FINISH, NULL);
    ESP_LOGI(TAG, "BEGIN width=%d height=%d draw_buf_bytes=%u double_buf=%d", width, height,
             (unsigned)lv_display_get_draw_buf_size(display), lv_display_is_double_buffered(display));
    esp_lv_adapter_unlock();
    vTaskDelay(pdMS_TO_TICKS(2000));
    heap("start");
    bool ok = pages();
    heap("end"); /* Keep B0/B1 memory measurements ahead of the optional local HTTP client. */
#ifdef ASHARE_BENCH_POWER
    if (ok) ok = power_checks();
#endif
    if (esp_lv_adapter_lock(TIMEOUT_MS) == ESP_OK) {
        unsigned wait = now_us();
        while (atomic_load(&pending) && now_us() - wait < 1000000u) vTaskDelay(1);
        unsigned count = atomic_load(&flushes), done = atomic_load(&completions), bad = atomic_load(&errors);
        ESP_LOGI(TAG, "DRAW flushes=%u completions=%u errors=%u", count, done, bad);
        ok = ok && count && count == done && !bad;
        esp_lv_adapter_unlock();
    } else ok = false;
    atomic_store(&force_dashboard, false);
    const char *result = ok ? "PASS" : "FAIL";
#ifdef ASHARE_BENCH_POWER
    if (ok && phone_skipped) result = "PARTIAL";
#endif
    ESP_LOGI(TAG, "RESULT %s", result);
}
