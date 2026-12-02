#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Open the calendar's NVS namespace. Call after dash_store_init(), before tasks start. */
esp_err_t calendar_init(void);

/** Return 1 for a trading day, 0 for a closure, or -1 for an invalid date or unknown year.
 *  Pass the exchange's local (Beijing) civil date. The 2026 calendar is built in.
 *  Saturdays and Sundays are always closed in every known year, including make-up workdays.
 */
int calendar_day(int year, int month, int day);

/** Atomically install or replace one complete year's list of exchange closures (2027–2099).
 *  closed_dates is a nonempty, NUL-terminated list of unique YYYY-MM-DD dates in that year,
 *  separated by commas or newlines (LF or CRLF). Spaces/tabs around dates and a final
 *  newline are allowed. Weekends can be included or omitted. Unlisted weekdays trade.
 *  Returns ESP_OK on success, ESP_ERR_INVALID_ARG for invalid input, ESP_ERR_INVALID_STATE
 *  before initialization, or the underlying storage error. Other years retain their calendars.
 */
esp_err_t calendar_import(int year, const char *closed_dates);

#ifdef __cplusplus
}
#endif
