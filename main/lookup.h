#pragma once

#include "dashboard.h"

#define DASH_SEARCH_MAX 8
#define DASH_SEARCH_QUERY_BYTES 48  /* Maximum UTF-8 bytes, excluding NUL. */

typedef struct {
    size_t count;
    security_t items[DASH_SEARCH_MAX];  /* UTF-8 name, sh/sz + six digits, asset_kind_t. */
} dash_search_result_t;

typedef enum {
    DASH_SEARCH_OK,          /* Live source, including a successful empty result. */
    DASH_SEARCH_LOCAL,       /* Matches from the built-in public directory. */
    DASH_SEARCH_UNAVAILABLE, /* Offline or upstream failure, no local match. */
    DASH_SEARCH_INVALID,     /* Invalid UTF-8, invisible/oversized input, or NULL argument. */
} dash_search_status_t;

/* Synchronous explicit search. Only the supplied term is sent to public HTTPS services.
 * One live search at a time, with a 4500 ms caller wait budget. Offline or busy callers
 * use the local directory. Only items[0..count) are valid. INVALID and UNAVAILABLE
 * set count to zero when out is supplied. */
dash_search_status_t dash_lookup_search(const char *query, bool online, dash_search_result_t *out);

/* For a paired user's explicit preview. Name is hex of the provider's GB18030 bytes. */
bool dash_lookup(const char *symbol, char name_hex[129], double *price, time_t *asof);
