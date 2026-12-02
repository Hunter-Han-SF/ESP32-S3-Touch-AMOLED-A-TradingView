#include "calendar.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#define BUILTIN_YEAR 2026
#define LAST_YEAR 2099
#define BITMAP_BYTES ((366 + 7) / 8)

/* Namespace trade_calendar, key v1_YYYY: a 46-byte bitmap, Jan 1 in bit 0 of byte 0.
 * Each year is a single NVS value. Only the most recently consulted year needs RAM. */
static const char calendar_namespace[] = "trade_calendar";
static nvs_handle_t reader;
static SemaphoreHandle_t mutex;
static int cached_year;
static bool cached_known;
static uint8_t cached_closed[BITMAP_BYTES];

static bool leap_year(int year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

/* Zero-based Gregorian day of year, or -1 for a nonexistent civil date. */
static int day_index(int year, int month, int day)
{
    static const int month_start[] = {0,31,59,90,120,151,181,212,243,273,304,334,365};
    if (month < 1 || month > 12) return -1;
    bool leap = leap_year(year);
    int days = month_start[month] - month_start[month - 1] + (month == 2 && leap);
    if (day < 1 || day > days) return -1;
    return month_start[month - 1] + (month > 2 && leap) + day - 1;
}

static bool weekend(int year, int index)
{
    /* 0001-01-01 was Monday (1); each preceding ordinary year shifts Jan 1 by one. */
    int y = year - 1;
    int weekday = (1 + y + y / 4 - y / 100 + y / 400 + index) % 7;
    return weekday == 0 || weekday == 6;
}

static bool builtin_holiday(int month, int day)
{
    /* SSE and SZSE 2026 annual closure notices, inclusive month/day pairs. */
    static const int closures[][2] = {{101,103},{215,223},{404,406},{501,505},
                                      {619,621},{925,927},{1001,1007}};
    int md = month * 100 + day;
    for (size_t i = 0; i < sizeof(closures) / sizeof(closures[0]); ++i) {
        if (md >= closures[i][0] && md <= closures[i][1]) return true;
    }
    return false;
}

esp_err_t calendar_init(void)
{
    if (mutex) return ESP_OK;
    esp_err_t err = nvs_open(calendar_namespace, NVS_READWRITE, &reader);
    if (err != ESP_OK) return err;
    mutex = xSemaphoreCreateMutex();
    if (!mutex) {
        nvs_close(reader);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void load_year(int year)
{
    char key[16];
    snprintf(key, sizeof(key), "v1_%04d", year);
    size_t size = sizeof(cached_closed);
    esp_err_t err = nvs_get_blob(reader, key, cached_closed, &size);
    /* A missing year can stay cached until import. Retry flash errors on the next lookup. */
    cached_year = (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) ? year : 0;
    static const uint8_t empty[BITMAP_BYTES] = {0};
    int last_byte_bits = (365 + leap_year(year)) % 8;
    cached_known = err == ESP_OK && size == sizeof(cached_closed) &&
                   !(cached_closed[BITMAP_BYTES - 1] >> last_byte_bits) &&
                   memcmp(cached_closed, empty, sizeof(empty)) != 0;
}

int calendar_day(int year, int month, int day)
{
    if (year < BUILTIN_YEAR || year > LAST_YEAR) return -1;
    int index = day_index(year, month, day);
    if (index < 0) return -1;
    bool is_weekend = weekend(year, index);
    if (year == BUILTIN_YEAR) return !(is_weekend || builtin_holiday(month, day));
    if (!mutex) return -1;

    xSemaphoreTake(mutex, portMAX_DELAY);
    if (cached_year != year) load_year(year);
    int result = -1;
    if (cached_known) {
        bool closed = (cached_closed[index / 8] & (1u << (index % 8))) != 0;
        result = !(is_weekend || closed);
    }
    xSemaphoreGive(mutex);
    return result;
}

/* The caller checks token length before reading any of these digits. */
static int decimal_digits(const char *s, int count)
{
    int value = 0;
    for (int i = 0; i < count; ++i) {
        if (s[i] < '0' || s[i] > '9') return -1;
        value = value * 10 + (s[i] - '0');
    }
    return value;
}

static bool parse_closures(int year, const char *text, uint8_t *closed)
{
    for (;;) {
        const char *delimiter = text + strcspn(text, ",\r\n");
        const char *end = delimiter;
        while (text < end && (*text == ' ' || *text == '\t')) ++text;
        while (text < end && (end[-1] == ' ' || end[-1] == '\t')) --end;
        if (end - text != 10 || text[4] != '-' || text[7] != '-' ||
            decimal_digits(text, 4) != year) return false;
        int index = day_index(year, decimal_digits(text + 5, 2), decimal_digits(text + 8, 2));
        if (index < 0) return false;
        uint8_t mask = 1u << (index % 8);
        if (closed[index / 8] & mask) return false;
        closed[index / 8] |= mask;

        if (*delimiter == '\0') return true;
        if (*delimiter == '\r' && *++delimiter != '\n') return false;
        text = delimiter + 1;
        if (*delimiter == '\n' && *text == '\0') return true;
    }
}

esp_err_t calendar_import(int year, const char *closed_dates)
{
    uint8_t closed[BITMAP_BYTES] = {0};
    if (year <= BUILTIN_YEAR || year > LAST_YEAR || !closed_dates ||
        !parse_closures(year, closed_dates, closed)) return ESP_ERR_INVALID_ARG;
    if (!mutex) return ESP_ERR_INVALID_STATE;

    char key[16];
    snprintf(key, sizeof(key), "v1_%04d", year);
    xSemaphoreTake(mutex, portMAX_DELAY);
    /* A separate write handle prevents a failed transaction from leaking into a later commit. */
    nvs_handle_t writer;
    esp_err_t err = nvs_open(calendar_namespace, NVS_READWRITE, &writer);
    if (err == ESP_OK) {
        err = nvs_set_blob(writer, key, closed, sizeof(closed));
        if (err == ESP_OK) err = nvs_commit(writer);
        nvs_close(writer);
    }
    if (err == ESP_OK) {
        memcpy(cached_closed, closed, sizeof(closed));
        cached_year = year;
        cached_known = true;
    }
    xSemaphoreGive(mutex);
    return err;
}
