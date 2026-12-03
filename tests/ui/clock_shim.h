#pragma once
#define _POSIX_C_SOURCE 200809L
#include <time.h>
#ifdef _MSC_VER
static inline struct tm *gmtime_r(const time_t *s, struct tm *out) {
    return gmtime_s(out, s) == 0 ? out : NULL;
}
#endif
time_t host_time(time_t *);
#define time host_time
