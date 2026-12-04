cmake_minimum_required(VERSION 3.16)
set(IDF_TARGET esp32s3)
set(COMPONENTS main)
option(ASHARE_DEVICE_TEST "Build the on-board regression tests" OFF)
option(ASHARE_DEVICE_BENCH "Build the on-board display benchmark" OFF)
option(ASHARE_BENCH_POWER "Exercise the power policy in the on-board benchmark" OFF)
option(ASHARE_LCD_80MHZ "Test the Waveshare QSPI LCD at 80 MHz (default 40 MHz)" OFF)
if(ASHARE_DEVICE_TEST AND ASHARE_DEVICE_BENCH)
    message(FATAL_ERROR "ASHARE_DEVICE_TEST and ASHARE_DEVICE_BENCH select separate firmware images")
endif()
if(ASHARE_BENCH_POWER AND NOT ASHARE_DEVICE_BENCH)
    message(FATAL_ERROR "ASHARE_BENCH_POWER requires ASHARE_DEVICE_BENCH")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ashare_dashboard)
idf_component_get_property(dashboard_lib main COMPONENT_LIB)

if(ASHARE_LCD_80MHZ)
    # The BSP owns the panel and its rotation state. Redirect its SPI I/O factory at compile time.
    idf_component_get_property(bsp_lib waveshare__esp32_s3_touch_amoled_2_16 COMPONENT_LIB)
    target_compile_definitions(${bsp_lib} PRIVATE esp_lcd_new_panel_io_spi=ashare_bsp_new_panel_io_spi)
    target_compile_definitions(${dashboard_lib} PRIVATE ASHARE_LCD_80MHZ=1)
    message(STATUS "Waveshare QSPI LCD clock trial enabled (80 MHz)")
endif()

if(ASHARE_DEVICE_TEST OR ASHARE_DEVICE_BENCH)
    target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE
        -Wl,--wrap=app_main
        -Wl,--wrap=dash_network_status
        -Wl,--wrap=dash_data_view
        -Wl,--wrap=esp_lcd_panel_draw_bitmap
        -Wl,--wrap=esp_lcd_panel_io_register_event_callbacks)
endif()

if(ASHARE_DEVICE_TEST)
    target_compile_definitions(${dashboard_lib} PRIVATE ASHARE_DEVICE_TEST=1)
    target_sources(${dashboard_lib} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests/device/test_display.c")
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/main/board.c" TARGET_DIRECTORY ${dashboard_lib}
        APPEND PROPERTY COMPILE_DEFINITIONS gpio_get_level=ashare_test_gpio_get_level)
    target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE -Wl,--wrap=dash_ui_input)
elseif(ASHARE_DEVICE_BENCH)
    target_sources(${dashboard_lib} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests/device/benchmark.c")
    target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE -Wl,--wrap=nvs_open)
    if(ASHARE_BENCH_POWER)
        target_compile_definitions(${dashboard_lib} PRIVATE ASHARE_BENCH_POWER=1)
        target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE
            -Wl,--wrap=dash_power_save_mode
            -Wl,--wrap=esp_lv_adapter_pause
            -Wl,--wrap=esp_lv_adapter_resume
            -Wl,--wrap=i2c_master_transmit_receive)
    endif()
endif()
