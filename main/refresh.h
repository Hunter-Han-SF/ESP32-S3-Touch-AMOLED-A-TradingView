#pragma once

#include <stdbool.h>
#include <stdint.h>

static const uint16_t dash_refresh_intervals[] = {1, 3, 5, 10, 30};
enum { DASH_REFRESH_COUNT = sizeof(dash_refresh_intervals) / sizeof(dash_refresh_intervals[0]) };

static inline bool dash_refresh_valid(int seconds)
{
    for (int i = 0; i < DASH_REFRESH_COUNT; ++i) {
        if (dash_refresh_intervals[i] == seconds) return true;
    }
    return false;
}
