#pragma once

/* MSVC has no POSIX strings.h. The runner also preincludes this shim for the
 * separate market_parse.c translation unit, which uses the POSIX UTC date API. */
#include <string.h>
#include <time.h>

#define strcasecmp _stricmp
#define strtok_r strtok_s

static inline struct tm *gmtime_r(const time_t *stamp, struct tm *out)
{
    return gmtime_s(out, stamp) == 0 ? out : NULL;
}
