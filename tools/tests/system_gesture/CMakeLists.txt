cmake_minimum_required(VERSION 3.20)
project(system_gesture LANGUAGES C CXX)
enable_testing()
set(CMAKE_C_STANDARD 11)
get_filename_component(repo "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(LV_CONF_SKIP ON CACHE BOOL "")
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "")
set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "")
set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "")
add_subdirectory("${repo}/managed_components/lvgl__lvgl" lvgl EXCLUDE_FROM_ALL)
target_compile_definitions(lvgl PUBLIC LV_USE_STDLIB_MALLOC=LV_STDLIB_CLIB)
set(stubs "${CMAKE_CURRENT_BINARY_DIR}/stubs")
file(MAKE_DIRECTORY "${stubs}/freertos")
file(WRITE "${stubs}/esp_err.h" "#pragma once\ntypedef int esp_err_t;\nenum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM, ESP_ERR_INVALID_ARG, ESP_ERR_NOT_FOUND, ESP_ERR_NVS_NOT_FOUND };\nconst char *esp_err_to_name(esp_err_t err);\n")
foreach(header periph_common drv_common esp_log esp_check esp_timer esp_lcd_touch esp_lvgl_port
               freertos/FreeRTOS freertos/task freertos/semphr nvs_flash)
    file(WRITE "${stubs}/${header}.h" "#include \"host.h\"\n")
endforeach()
file(WRITE "${stubs}/fw_common.h" "#include \"host.h\"\n#include \"fw_app_mgr.h\"\n#include \"fw_asset.h\"\n#include \"fw_statusbar.h\"\n#include \"fw_theme.h\"\n#include \"fw_ui.h\"\n#include \"fw_input.h\"\n")
file(WRITE "${stubs}/svc_common.h" "#include \"host.h\"\n#include \"svc_settings.h\"\n#include \"svc_power.h\"\n#include \"svc_event_bus.h\"\n")
add_executable(system_gesture test.c
    "${repo}/main/framework/src/fw_gesture.c"
    "${repo}/main/framework/src/fw_input.c"
    "${repo}/main/framework/src/fw_ui.c"
    "${repo}/main/framework/assets/fw_fonts.c"
    "${repo}/main/framework/assets/fw_icons.c"
    "${repo}/main/peripherals/src/periph_touch.c"
    "${repo}/main/services/src/svc_settings.c"
    "${repo}/main/apps/app_settings/app_settings.c")
target_include_directories(system_gesture PRIVATE "${stubs}" .
    "${repo}/main/framework/include" "${repo}/main/peripherals/include"
    "${repo}/main/services/include" "${repo}/main/apps/app_settings")
target_link_libraries(system_gesture PRIVATE lvgl)
if(MSVC)
    target_compile_options(system_gesture PRIVATE /utf-8 /W3)
    target_compile_definitions(system_gesture PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME edge_recognizer COMMAND system_gesture state)
add_test(NAME input_claim_and_passthrough COMMAND system_gesture input)
add_test(NAME wake_cancel_and_idle COMMAND system_gesture cancel)
add_test(NAME toast_modal_panel_lifecycle COMMAND system_gesture overlays)
add_test(NAME persistent_switches_and_settings COMMAND system_gesture settings)
set_tests_properties(edge_recognizer input_claim_and_passthrough wake_cancel_and_idle
    toast_modal_panel_lifecycle persistent_switches_and_settings PROPERTIES TIMEOUT 20)
