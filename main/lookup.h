#pragma once

#include <stdbool.h>
#include <time.h>

/* For a paired user's explicit preview. Name is hex of the provider's GB18030 bytes. */
bool dash_lookup(const char *symbol, char name_hex[129], double *price, time_t *asof);
