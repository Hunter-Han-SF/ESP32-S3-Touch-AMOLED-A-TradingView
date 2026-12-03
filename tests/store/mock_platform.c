#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Single-threaded lock double catches recursive takes and unmatched gives. */
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return calloc(1, sizeof(bool)); }

int xSemaphoreTake(SemaphoreHandle_t lock, uint32_t ticks)
{
    (void)ticks;
    assert(lock && !*lock);
    *lock = true;
    return 1;
}

int xSemaphoreGive(SemaphoreHandle_t lock)
{
    assert(lock && *lock);
    *lock = false;
    return 1;
}

/* One file per committed key in this scenario's temporary working directory.
 * Pending values belong to the handle and disappear when its process exits. */
typedef struct pending_blob {
    char key[16];
    void *data;
    size_t size;
    struct pending_blob *next;
} pending_blob;

struct mock_nvs {
    char name[16];
    pending_blob *pending;
};

static bool fail_open, fail_set, fail_commit;
static const char *fail_get_key;
static int cut_commit, fail_selector;
void mock_fail_selector(int after_durable_write) { fail_selector = after_durable_write ? 2 : 1; }
void mock_fail_next_open(void) { fail_open = true; }
void mock_fail_next_get(const char *key) { fail_get_key = key; }
void mock_cut_on_commit(int after_write) { cut_commit = after_write ? 2 : 1; }
void mock_fail_next_set(void) { fail_set = true; }
void mock_fail_next_commit(void) { fail_commit = true; }
esp_err_t nvs_flash_init(void) { return ESP_OK; }

esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *out)
{
    assert(mode == NVS_READWRITE && strlen(name) < sizeof((*out)->name));
    if (fail_open) {
        fail_open = false;
        return ESP_FAIL;
    }
    *out = calloc(1, sizeof(**out));
    assert(*out);
    strcpy((*out)->name, name);
    return ESP_OK;
}

static pending_blob *lookup(nvs_handle_t handle, const char *key)
{
    for (pending_blob *b = handle->pending; b; b = b->next) {
        if (strcmp(key, b->key) == 0) return b;
    }
    return NULL;
}

static FILE *open_blob(nvs_handle_t handle, const char *key, const char *mode)
{
    char path[40];
    assert(strlen(key) < 16);
    snprintf(path, sizeof(path), "%s.%s", handle->name, key);
    return fopen(path, mode);
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *data, size_t size)
{
    if (fail_set) {
        fail_set = false;
        return ESP_FAIL;
    }
    pending_blob *b = lookup(handle, key);
    if (!b) {
        b = calloc(1, sizeof(*b));
        assert(b && strlen(key) < sizeof(b->key));
        strcpy(b->key, key);
        b->next = handle->pending;
        handle->pending = b;
    }
    free(b->data);
    b->data = malloc(size);
    assert(b->data);
    memcpy(b->data, data, size);
    b->size = size;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *data, size_t *size)
{
    if (fail_get_key && !strcmp(key, fail_get_key)) {
        fail_get_key = NULL;
        return ESP_FAIL;
    }
    pending_blob *b = lookup(handle, key);
    FILE *file = NULL;
    size_t length;
    if (b) {
        if (!b->data) return ESP_ERR_NVS_NOT_FOUND;
        length = b->size;
    } else {
        file = open_blob(handle, key, "rb");
        if (!file) return errno == ENOENT ? ESP_ERR_NVS_NOT_FOUND : ESP_FAIL;
        assert(fseek(file, 0, SEEK_END) == 0);
        long end = ftell(file);
        assert(end >= 0);
        length = (size_t)end;
        rewind(file);
    }
    esp_err_t err = ESP_OK;
    if (data && *size < length) err = ESP_ERR_NVS_INVALID_LENGTH;
    else if (data && b) memcpy(data, b->data, length);
    else if (data) assert(fread(data, 1, length, file) == length);
    *size = length;
    if (file) fclose(file);
    return err;
}

esp_err_t nvs_get_u8(nvs_handle_t handle, const char *key, uint8_t *value)
{
    size_t n = sizeof(*value);
    return nvs_get_blob(handle, key, value, &n);
}

esp_err_t nvs_set_u8(nvs_handle_t handle, const char *key, uint8_t value)
{
    if (fail_selector) {
        int failure = fail_selector;
        fail_selector = 0;
        if (failure == 1) return ESP_FAIL;
        FILE *f = open_blob(handle, key, "wb");
        assert(f && fwrite(&value, 1, 1, f) == 1 && fclose(f) == 0);
        return ESP_ERR_NVS_REMOVE_FAILED;
    }
    return nvs_set_blob(handle, key, &value, sizeof(value));
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key)
{
    size_t len = 0;
    esp_err_t err = nvs_get_blob(handle, key, NULL, &len);
    if (err != ESP_OK) return err;
    pending_blob *b = lookup(handle, key);
    if (!b) {
        b = calloc(1, sizeof(*b));
        assert(b && strlen(key) < sizeof(b->key));
        strcpy(b->key, key);
        b->next = handle->pending;
        handle->pending = b;
    }
    free(b->data);
    b->data = NULL;
    b->size = 0;
    return ESP_OK;
}

static void discard_pending(nvs_handle_t handle)
{
    while (handle->pending) {
        pending_blob *b = handle->pending;
        handle->pending = b->next;
        free(b->data);
        free(b);
    }
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    if (fail_commit) {
        fail_commit = false;
        return ESP_FAIL;
    }
    bool publishing = lookup(handle, "banks") != NULL;
    if (publishing && cut_commit == 1) _Exit(EXIT_SUCCESS);
    for (pending_blob *b = handle->pending; b; b = b->next) {
        if (!b->data) {
            char path[40];
            snprintf(path, sizeof(path), "%s.%s", handle->name, b->key);
            assert(remove(path) == 0);
        } else {
            FILE *file = open_blob(handle, b->key, "wb");
            assert(file && fwrite(b->data, 1, b->size, file) == b->size);
            assert(fclose(file) == 0);
        }
    }
    if (publishing && cut_commit == 2) _Exit(EXIT_SUCCESS);
    discard_pending(handle);
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle)
{
    discard_pending(handle);
    free(handle);
}
