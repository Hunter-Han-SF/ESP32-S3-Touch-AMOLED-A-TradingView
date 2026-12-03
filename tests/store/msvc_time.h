#pragma once

#include <time.h>

/* market_parse.c uses POSIX argument order and returns the output pointer. */
static inline struct tm *gmtime_r(const time_t *utc, struct tm *out)
{
    return gmtime_s(out, utc) == 0 ? out : NULL;
}
