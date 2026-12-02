#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef bool *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
int xSemaphoreTake(SemaphoreHandle_t lock, uint32_t ticks);
int xSemaphoreGive(SemaphoreHandle_t lock);
