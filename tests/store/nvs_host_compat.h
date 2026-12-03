#pragma once
#include <cstring>
/* Storage::fillEntryInfo uses BSD strlcpy; avoid a dependency on libbsd. */
#if !__has_include(<bsd/string.h>)
static inline size_t nvs_host_strlcpy(char *dst, const char *src, size_t n)
{
    size_t len = std::strlen(src);
    if (n) {
        size_t copied = len < n ? len : n - 1;
        std::memcpy(dst, src, copied);
        dst[copied] = '\0';
    }
    return len;
}
#define strlcpy nvs_host_strlcpy
#endif
