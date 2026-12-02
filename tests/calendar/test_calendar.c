#include "calendar.h"
#include "nvs.h"

#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static void check_builtin(void)
{
    static const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    static const int closed_weekdays[] = {101,102,216,217,218,219,220,223,406,501,504,
                                          505,619,925,1001,1002,1005,1006,1007};
    int weekday = 4; /* Thursday, January 1, 2026 */
    for (int month = 1; month <= 12; ++month) {
        for (int day = 1; day <= days[month - 1]; ++day) {
            bool trading = weekday != 0 && weekday != 6;
            for (size_t i = 0; i < sizeof(closed_weekdays) / sizeof(closed_weekdays[0]); ++i) {
                if (month * 100 + day == closed_weekdays[i]) trading = false;
            }
            assert(calendar_day(2026, month, day) == trading);
            weekday = (weekday + 1) % 7;
        }
    }
}

static void check_retained(void)
{
    assert(calendar_day(2027, 1, 1) == 0);
    assert(calendar_day(2027, 1, 2) == 0); /* Saturday, omitted from imported list */
    assert(calendar_day(2027, 1, 4) == 1);
    assert(calendar_day(2027, 2, 8) == 1);
    assert(calendar_day(2027, 12, 31) == 0);
    assert(calendar_day(2028, 2, 28) == 1);
    assert(calendar_day(2028, 2, 29) == 0);
    assert(calendar_day(2028, 3, 1) == 1);
    assert(calendar_day(2099, 12, 31) == 0);
    assert(calendar_day(2029, 1, 1) == -1);
    check_builtin();
}

static void test_import(void)
{
    assert(calendar_day(2027, 1, 2) == -1);
    assert(calendar_import(2027, "2027-02-08") == ESP_OK);
    assert(calendar_day(2027, 2, 8) == 0);
    assert(calendar_import(2027, "\t2027-12-31 , 2027-01-01\r\n2027-01-03\n") == ESP_OK);
    assert(calendar_import(2028, "2028-02-29\n2028-12-31") == ESP_OK);
    assert(calendar_import(2099, "2099-12-31") == ESP_OK);
    check_retained();

    static const char *const invalid[] = {
        NULL, "", " \t", "\n", "2027-1-01", "2027-01-1", "27-01-01", " 2027-01- 1",
        "2027-02-29", "2027-00-01", "2027-13-01", "2027-01-00", "2027-04-31", "2027-01-99",
        "2026-01-01", "2027-01-01,2028-01-02", "2027-01-01, 2027-01-01", "2027-01-03\n2027-01-03",
        "2027-01-01;2027-01-02", "2027-01-01 2027-01-02", ",2027-01-01", "2027-01-01,",
        "2027-01-01,,2027-01-02", "2027-01-01\n\n", "2027-01-01\r2027-01-02", "2027-01-01\r",
        "2027-01-01x", "202A-01-01", "2027-0A-01", "2027-01-0A", "2027/01/01", "2027-01/01",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(calendar_import(2027, invalid[i]) == ESP_ERR_INVALID_ARG);
    }
    assert(calendar_import(2026, "2026-01-07") == ESP_ERR_INVALID_ARG);
    assert(calendar_import(2100, "2100-01-01") == ESP_ERR_INVALID_ARG);
    assert(calendar_day(INT_MIN, 1, 1) == -1);
    assert(calendar_day(INT_MAX, 1, 1) == -1);
    assert(calendar_day(2026, INT_MIN, 1) == -1);
    assert(calendar_day(2026, INT_MAX, 1) == -1);
    assert(calendar_day(2026, 1, INT_MAX) == -1);
    assert(calendar_day(2026, 2, 29) == -1);
    assert(calendar_day(2028, 2, 30) == -1);
    assert(calendar_day(2027, 6, 31) == -1);
    assert(calendar_day(2027, 4, INT_MIN) == -1);
    check_retained();

    mock_fail_next_set();
    assert(calendar_import(2027, "2027-02-08") == ESP_FAIL);
    check_retained();
    mock_fail_next_commit();
    assert(calendar_import(2027, "2027-02-08") == ESP_FAIL);
    assert(calendar_import(2028, "2028-02-29") == ESP_OK);
    mock_fail_next_commit();
    assert(calendar_import(2029, "2029-01-01") == ESP_FAIL);
    assert(calendar_import(2099, "2099-12-31") == ESP_OK);
    check_retained();
}

static void test_corrupt_record(void)
{
    /* Truncated, oversized, empty and out-of-year bitmaps all remain unknown. */
    nvs_handle_t handle;
    assert(nvs_open("trade_calendar", NVS_READWRITE, &handle) == ESP_OK);
    unsigned char bytes[47] = {0};
    assert(nvs_set_blob(handle, "v1_2030", bytes, 45) == ESP_OK);
    assert(nvs_set_blob(handle, "v1_2031", bytes, 47) == ESP_OK);
    assert(nvs_set_blob(handle, "v1_2032", bytes, 46) == ESP_OK);
    bytes[45] = 0x20; /* day 366 of a non-leap year */
    assert(nvs_set_blob(handle, "v1_2033", bytes, 46) == ESP_OK);
    assert(nvs_commit(handle) == ESP_OK);
    nvs_close(handle);
    for (int year = 2030; year <= 2033; ++year) assert(calendar_day(year, 1, 1) == -1);
    assert(calendar_import(2033, "2033-01-03") == ESP_OK);
    assert(calendar_day(2033, 1, 3) == 0);
    assert(calendar_day(2033, 1, 4) == 1);
    check_retained();
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    check_builtin(); /* offline lookup before NVS startup */
    assert(calendar_day(2027, 1, 1) == -1);
    assert(calendar_import(2027, "2027-01-01") == ESP_ERR_INVALID_STATE);
    assert(calendar_init() == ESP_OK);
    assert(calendar_init() == ESP_OK);
    if (strcmp(argv[1], "import") == 0) {
        test_import();
    } else {
        assert(strcmp(argv[1], "reboot") == 0);
        check_retained();
        test_corrupt_record();
    }
    printf("PASS calendar %s\n", argv[1]);
    return 0;
}
