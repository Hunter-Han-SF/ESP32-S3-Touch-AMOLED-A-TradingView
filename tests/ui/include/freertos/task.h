#pragma once

/* The host pumps LVGL synchronously while running the real UI callbacks. */
typedef void *TaskHandle_t;
static inline TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (TaskHandle_t)1; }
static inline void xTaskNotifyGive(TaskHandle_t worker) { (void)worker; }
