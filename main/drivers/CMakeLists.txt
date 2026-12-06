idf_component_register(
    SRC_DIRS src
    INCLUDE_DIRS include
    REQUIRES esp_driver_i2c esp_driver_gpio esp_driver_ledc esp_driver_spi esp_lcd esp_lcd_touch esp32-camera
    PRIV_REQUIRES esp_lcd_touch_ft5x06
)

if(SZPI_DISPLAY_CHECK AND NOT SZPI_DISPLAY_FINAL)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_DISPLAY_EXPERIMENTAL_DIRECT=1)
endif()

if(CONFIG_IDF_TARGET_ESP32S3 AND CONFIG_CAMERA_PSRAM_DMA)
    if(SZPI_CAM_PRESENT_CHECK)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_CAM_PRESENT_CHECK=1)
    endif()
    # camera_cache_align.c 随 esp32-camera 编译，可访问其私有描述符。
    target_link_options(${COMPONENT_LIB} INTERFACE "LINKER:--wrap=ll_cam_start")
endif()

if(SZPI_FOREGROUND_CHECK AND SZPI_CAMERA_RAW_PROBE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_CAMERA_RAW_PROBE=1)
endif()

if(SZPI_CAM_OPEN_CHECK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_CAM_OPEN_CHECK=1)
endif()
