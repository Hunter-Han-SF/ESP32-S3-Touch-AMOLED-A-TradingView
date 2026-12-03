#pragma once

/* Quote persistence fixtures do not enter the JSON chart and sector parsers. */
#include <stddef.h>
#include <stdlib.h>

typedef struct cJSON { struct cJSON *child, *next; double valuedouble; } cJSON;
#define cJSON_ArrayForEach(item, array) \
    for ((item) = (array)->child; (item); (item) = (item)->next)

static inline cJSON *cJSON_GetObjectItemCaseSensitive(const cJSON *obj, const char *key)
{ (void)obj; (void)key; abort(); }
static inline cJSON *cJSON_GetArrayItem(const cJSON *obj, int index)
{ (void)obj; (void)index; abort(); }
static inline char *cJSON_GetStringValue(const cJSON *obj)
{ (void)obj; abort(); }
static inline double cJSON_GetNumberValue(const cJSON *obj) { (void)obj; abort(); }
static inline int cJSON_GetArraySize(const cJSON *obj) { (void)obj; abort(); }
static inline int cJSON_IsArray(const cJSON *obj) { (void)obj; abort(); }
static inline int cJSON_IsNumber(const cJSON *obj) { (void)obj; abort(); }
static inline int cJSON_IsObject(const cJSON *obj) { (void)obj; abort(); }
static inline cJSON *cJSON_ParseWithLengthOpts(const char *s, size_t n, const char **end, int terminated)
{ (void)s; (void)n; (void)end; (void)terminated; abort(); }
static inline void cJSON_Delete(cJSON *obj) { (void)obj; abort(); }
