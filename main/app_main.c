#include <stdlib.h>
#include <time.h>
#include "board.h"
#include "board_display.h"
#include "calendar.h"
#include "dashboard.h"
#include "esp_log.h"

void app_main(void)
{
    setenv("TZ", "CST-8", 1);
    tzset();
    ESP_ERROR_CHECK(dash_store_init());
    esp_err_t calendar_err = calendar_init();
    if (calendar_err != ESP_OK) ESP_LOGW("dashboard", "Using built-in calendar: %s", esp_err_to_name(calendar_err));
    board_pm_init();
    esp_err_t err = board_display_start();
    if (err != ESP_OK) {
        ESP_LOGE("dashboard", "Display initialization failed: %s", esp_err_to_name(err));
        return;
    }
    err = dash_board_start();
    if (err != ESP_OK) ESP_LOGW("dashboard", "Board inputs: %s", esp_err_to_name(err));
    err = dash_network_start();
    if (err != ESP_OK) ESP_LOGW("dashboard", "Network startup: %s", esp_err_to_name(err));
    dash_data_start();
    ESP_ERROR_CHECK(dash_ui_start());
}
