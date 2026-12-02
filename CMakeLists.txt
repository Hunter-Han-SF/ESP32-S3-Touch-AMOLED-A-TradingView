cmake_minimum_required(VERSION 3.16)
set(IDF_TARGET esp32s3)
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ashare_dashboard)

# Separate on-board regression build. The normal firmware has no synthetic inputs.
if(ASHARE_DEVICE_TEST)
    idf_component_get_property(dashboard_lib main COMPONENT_LIB)
    target_sources(${dashboard_lib} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests/device/test_display.c")
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/main/board.c" TARGET_DIRECTORY ${dashboard_lib}
        APPEND PROPERTY COMPILE_DEFINITIONS gpio_get_level=ashare_test_gpio_get_level)
    target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE
        -Wl,--wrap=app_main -Wl,--wrap=dash_network_status -Wl,--wrap=dash_ui_input
        -Wl,--wrap=dash_data_view -Wl,--wrap=esp_lcd_panel_draw_bitmap
        -Wl,--wrap=esp_lcd_panel_io_register_event_callbacks)
endif()
