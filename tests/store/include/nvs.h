#pragma once

#include <stddef.h>
#include "esp_err.h"

typedef struct mock_nvs *nvs_handle_t;
enum { NVS_READWRITE = 1 };
esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *out);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *data, size_t *size);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *data, size_t size);
esp_err_t nvs_commit(nvs_handle_t handle);
void nvs_close(nvs_handle_t handle);

/* One-shot failures. A failed commit leaves the handle's writes staged for retry. */
void mock_fail_next_set(void);
void mock_fail_next_commit(void);
