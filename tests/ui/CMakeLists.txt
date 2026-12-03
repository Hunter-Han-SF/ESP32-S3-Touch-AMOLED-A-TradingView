cmake_minimum_required(VERSION 3.24)
project(dashboard_ui_test LANGUAGES C CXX)
set(CMAKE_C_STANDARD 11)
set(FIRMWARE "${CMAKE_CURRENT_LIST_DIR}/../../main")
set(STORE_TEST "${CMAKE_CURRENT_LIST_DIR}/../store")
set(LV_BUILD_CONF_DIR "${CMAKE_CURRENT_LIST_DIR}" CACHE PATH "Host LVGL configuration")
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "")
set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "")
set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "")

set(LVGL_DIR "${CMAKE_CURRENT_LIST_DIR}/../../managed_components/lvgl__lvgl" CACHE PATH "LVGL source directory")
if(NOT EXISTS "${LVGL_DIR}/lvgl.h")
    message(FATAL_ERROR "Set -DLVGL_DIR to the extracted LVGL source directory, or run idf.py reconfigure at the firmware root.")
endif()
add_subdirectory("${LVGL_DIR}" lvgl-build EXCLUDE_FROM_ALL)

add_executable(ui_check test_ui.c host.c "${FIRMWARE}/ui.c" "${FIRMWARE}/ui_chart.c"
    "${FIRMWARE}/dash_font.c" "${FIRMWARE}/store.c" "${STORE_TEST}/mock_platform.c")
target_include_directories(ui_check PRIVATE include "${FIRMWARE}" "${STORE_TEST}/include")
target_link_libraries(ui_check PRIVATE lvgl::lvgl)
# Only the firmware UI uses the counted forwarders. Fixtures and the real store call its public API directly.
set_property(SOURCE "${FIRMWARE}/ui.c" PROPERTY COMPILE_DEFINITIONS
    dash_config_replace=ui_test_replace dash_portfolio_replace=ui_test_portfolio_replace
    dash_quote_get=ui_test_quote_get dash_portfolio_get=ui_test_portfolio_get
    dash_config_get=ui_test_config_get dash_store_revisions=ui_test_revisions)
if(MSVC)
    target_compile_options(ui_check PRIVATE /utf-8)
    target_compile_definitions(ui_check PRIVATE _CRT_SECURE_NO_WARNINGS)
    set(clock_flags /FIclock_shim.h)
else()
    target_link_libraries(ui_check PRIVATE m)
    set(clock_flags -include clock_shim.h)
endif()
set_property(SOURCE "${FIRMWARE}/ui.c" "${FIRMWARE}/ui_chart.c" PROPERTY COMPILE_OPTIONS "${clock_flags}")
set_target_properties(ui_check PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
