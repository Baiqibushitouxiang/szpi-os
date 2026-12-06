idf_component_register(
    SRC_DIRS src
    INCLUDE_DIRS include
    PRIV_REQUIRES esp_mm
    REQUIRES drivers esp_lcd esp_lcd_touch lvgl esp_lvgl_port esp_timer fatfs sdmmc spiffs esp_adc esp_driver_twai
             esp_driver_i2s esp_driver_uart esp_driver_gpio esp_driver_ledc esp_driver_sdmmc
)

if(SZPI_DISPLAY_CHECK)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC SZPI_DISPLAY_CHECK=1)
    if(NOT SZPI_DISPLAY_FINAL)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_DISPLAY_EXPERIMENTAL_DIRECT=1)
    endif()
endif()
if(SZPI_CAM_PRESENT_CHECK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_CAM_PRESENT_CHECK=1)
endif()
if(SZPI_PLATFORM_CHECK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SZPI_PLATFORM_CHECK=1)
endif()
