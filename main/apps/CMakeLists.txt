idf_component_register(
    SRC_DIRS src app_home app_scripts app_clock app_calendar app_weather app_wifi app_bt
             app_display app_sound app_file app_editor app_calc app_download app_music
             app_recorder app_camera app_stopwatch app_timer app_imu app_perf
             app_log app_about app_chess_clock app_reader app_catalog app_settings app_video
    INCLUDE_DIRS include app_home app_scripts app_clock app_calendar app_weather app_wifi
                 app_bt app_display app_sound app_file app_editor app_calc app_download
                 app_music app_recorder app_camera app_image app_stopwatch app_timer
                 app_imu app_perf app_log app_about app_chess_clock app_reader app_catalog app_settings app_video
    REQUIRES framework services lvgl esp_lvgl_port cjson esp_timer
    PRIV_REQUIRES lua mbedtls
)
target_sources(${COMPONENT_LIB} PRIVATE app_image/app_image.c app_image/image_index.c)
foreach(name pantry splitbill flashcards resistor nonogram packing habit loanbook mastermind tournament)
    target_add_binary_data(${COMPONENT_LIB} "${CMAKE_CURRENT_LIST_DIR}/../../packages/${name}.szapp" BINARY)
endforeach()
if(SZPI_CAM_PRESENT_CHECK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_CAM_PRESENT_CHECK=1)
endif()
if(SZPI_FOREGROUND_CHECK AND SZPI_CAM_FREEZE_CHECK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_CAM_FREEZE_CHECK=1)
endif()
if(SZPI_DISPLAY_CHECK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_DISPLAY_CHECK=1)
endif()
if(SZPI_PLATFORM_CHECK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_PLATFORM_CHECK=1)
endif()
if(SZPI_FOREGROUND_CHECK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_CAMERA_BENCH=1)
endif()
if(SZPI_DIRECTORY_CHECK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_DIRECTORY_CHECK=1)
endif()
