#pragma once

typedef int esp_err_t;
enum { ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_NO_MEM = 0x101,
       ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, ESP_ERR_NVS_NOT_FOUND = 0x1102,
       ESP_ERR_NVS_TYPE_MISMATCH = 0x1103, ESP_ERR_NVS_REMOVE_FAILED = 0x1108,
       ESP_ERR_NVS_INVALID_LENGTH = 0x110c };

static inline const char *esp_err_to_name(esp_err_t err)
{
    return err == ESP_OK ? "ESP_OK" : "mock NVS error";
}
