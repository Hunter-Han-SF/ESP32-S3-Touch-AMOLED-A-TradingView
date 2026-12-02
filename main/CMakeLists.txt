idf_component_register(
    SRCS "app_main.c" "board.c" "board_display.c" "board_rtc.c" "calendar.c"
         "dash_font.c" "lookup.c" "market.c" "market_parse.c" "network.c"
         "network_portal.c" "store.c" "ui.c" "ui_chart.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES nvs_flash esp_http_client esp_http_server esp_wifi esp_netif esp_event
                  esp_timer mbedtls json lwip esp_driver_gpio esp_driver_i2c esp_system esp_hw_support
    EMBED_TXTFILES "portal.html"
)
