#pragma once

#include "lookup.h"

#define LOOKUP_EASTMONEY_BYTES 8192
#define LOOKUP_TENCENT_BYTES 2048
#define LOOKUP_URL_BYTES (80 + 3 * DASH_SEARCH_QUERY_BYTES)

typedef enum { LOOKUP_EASTMONEY, LOOKUP_TENCENT } lookup_source_t;

typedef struct {
    char text[DASH_SEARCH_QUERY_BYTES + 1];
    char market[3];  /* Empty for an unrestricted search. */
    bool numeric, pinyin;
} lookup_query_t;

bool lookup_prepare_query(const char *text, lookup_query_t *query);
void lookup_build_url(lookup_source_t source, const lookup_query_t *query, char url[LOOKUP_URL_BYTES]);
/* body has length bytes plus a writable NUL terminator. No partial list on failure. */
bool lookup_parse_candidates(lookup_source_t source, char *body, size_t length,
                             const lookup_query_t *query, dash_search_result_t *out);
void lookup_local_candidates(const lookup_query_t *query, dash_search_result_t *out);
