idf_component_register(
    SRCS "app_main.c" "board.c" "board_display.c" "board_rtc.c" "calendar.c"
         "dash_font.c" "lookup.c" "lookup_parse.c" "market.c" "market_parse.c" "network.c"
         "network_portal.c" "store.c" "ui.c" "ui_chart.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES nvs_flash esp_http_client esp_http_server esp_wifi esp_netif esp_event
                  esp_timer esp_pm mbedtls json lwip esp_driver_gpio esp_driver_i2c esp_driver_spi esp_system esp_hw_support
                  esp_lcd espressif__esp_lcd_touch espressif__esp_lcd_co5300
    EMBED_TXTFILES "portal.html"
)

# Generate the browser representation on the build host. Both representations live in flash.
idf_build_get_property(python PYTHON)
set(portal_gz "${CMAKE_CURRENT_BINARY_DIR}/portal.html.gz")
add_custom_command(OUTPUT "${portal_gz}"
    COMMAND "${python}" "${COMPONENT_DIR}/portal_gzip.py" "${COMPONENT_DIR}/portal.html" "${portal_gz}"
    DEPENDS "${COMPONENT_DIR}/portal.html" "${COMPONENT_DIR}/portal_gzip.py"
    VERBATIM)
target_add_binary_data(${COMPONENT_LIB} "${portal_gz}" BINARY)
