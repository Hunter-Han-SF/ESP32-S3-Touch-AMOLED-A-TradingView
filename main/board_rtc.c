#include <stdatomic.h>
#include <sys/time.h>
#include <time.h>
#include "board.h"
#include "board_io.h"
#include "esp_log.h"

/* SensorLib/SensorPCF85063.hpp and REG/PCF85063Constants.h. The RTC stores
 * local civil time. app_main sets CST-8 before starting the board and SNTP. */
enum { RTC_CONTROL = 0, RTC_SECONDS = 4, RTC_STOP = 0x20, RTC_12H = 2, RTC_OS = 0x80 };
static atomic_bool sync_pending;

static unsigned from_bcd(uint8_t value)
{
    unsigned units = value & 15, tens = value >> 4;
    return units < 10 && tens < 10 ? 10 * tens + units : 255;
}

static uint8_t to_bcd(unsigned value)
{
    return (value / 10) * 16 + value % 10;
}

static bool rtc_decode(const uint8_t data[7], uint8_t control, time_t *stamp)
{
    if ((control & RTC_STOP) || (data[0] & RTC_OS)) return false;
    unsigned sec = from_bcd(data[0]), min = from_bcd(data[1] & 0x7f);
    unsigned hour = from_bcd(data[2] & ((control & RTC_12H) ? 0x1f : 0x3f));
    if (control & RTC_12H) {
        if (hour < 1 || hour > 12) return false;
        hour = hour % 12 + ((data[2] & 0x20) ? 12 : 0);
    }
    unsigned day = from_bcd(data[3] & 0x3f), month = from_bcd(data[5] & 0x1f);
    unsigned year = from_bcd(data[6]);
    if (sec > 59 || min > 59 || hour > 23 || day < 1 || day > 31 ||
        month < 1 || month > 12 || year < 24 || year > 99 || (data[4] & 7) > 6) return false;
    struct tm civil = {.tm_sec = sec, .tm_min = min, .tm_hour = hour, .tm_mday = day,
                       .tm_mon = month - 1, .tm_year = 100 + year, .tm_isdst = -1};
    *stamp = mktime(&civil);
    return *stamp != (time_t)-1 && civil.tm_mday == (int)day;
}

void board_rtc_seed(i2c_master_dev_handle_t rtc)
{
    if (time(NULL) >= 1704067200) return;  /* A valid retained system clock wins. */
    uint8_t ctl, data[7];
    time_t stamp;
    if (board_read(rtc, RTC_CONTROL, &ctl, 1) == ESP_OK &&
        board_read(rtc, RTC_SECONDS, data, sizeof(data)) == ESP_OK && rtc_decode(data, ctl, &stamp)) {
        struct timeval tv = {.tv_sec = stamp};
        if (settimeofday(&tv, NULL) == 0) ESP_LOGI("board", "Clock initialized from PCF85063");
    }
}

void dash_board_time_synced(void)
{
    atomic_store(&sync_pending, true);
}

void board_rtc_poll(i2c_master_dev_handle_t rtc, uint32_t now_ms)
{
    static uint32_t last_attempt_ms;
    static bool attempted;
    if (!rtc || (attempted && now_ms - last_attempt_ms < 600000) || !atomic_exchange(&sync_pending, false)) return;
    attempted = true;
    last_attempt_ms = now_ms;
    uint8_t ctl, old[7];
    time_t now = time(NULL), previous;
    struct tm civil;
    if (!localtime_r(&now, &civil) || civil.tm_year < 124 || civil.tm_year > 199) return;
    esp_err_t err = board_read(rtc, RTC_CONTROL, &ctl, 1);
    if (err == ESP_OK) err = board_read(rtc, RTC_SECONDS, old, sizeof(old));
    if (err == ESP_OK) {
        if (rtc_decode(old, ctl, &previous) && difftime(now, previous) >= -2 && difftime(now, previous) <= 2) return;
        uint8_t hours = to_bcd(civil.tm_hour);
        if (ctl & RTC_12H) {
            unsigned h = civil.tm_hour % 12;
            hours = to_bcd(h ? h : 12) | (civil.tm_hour >= 12 ? 0x20 : 0);
        }
        const uint8_t cmd[] = {RTC_SECONDS, to_bcd(civil.tm_sec), to_bcd(civil.tm_min), hours,
                               to_bcd(civil.tm_mday), civil.tm_wday, to_bcd(civil.tm_mon + 1),
                               to_bcd(civil.tm_year - 100)};
        err = i2c_master_transmit(rtc, cmd, sizeof(cmd), 20);
        if (err == ESP_OK && (ctl & RTC_STOP)) err = board_write(rtc, RTC_CONTROL, ctl & ~RTC_STOP);
    }
    if (err != ESP_OK) {
        atomic_store(&sync_pending, true);
        ESP_LOGW("board", "RTC sync: %s", esp_err_to_name(err));
    }
}
