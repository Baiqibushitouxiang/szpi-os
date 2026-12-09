# ESP-IDF 顶层构建脚本
# 语句顺序固定：cmake_minimum_required → EXTRA_COMPONENT_DIRS → include(project.cmake) → project()
cmake_minimum_required(VERSION 3.22)
option(SZPI_DIRECTORY_CHECK "验证 TF 卡目录应用及桌面启动" OFF)
option(SZPI_OPT_HOT_SOURCES "仅对相机、LCD 搬运和脚本运行器使用性能编译" ON)
option(SZPI_HOTPATH_CHECK "验证拍照期间的预览和已安装应用的加载" OFF)
option(SZPI_CAMERA_RAW_PROBE "在前台诊断构建中逐帧采样原始摄像头数据" OFF)
option(SZPI_CAMERA_CAPTURE_CHECK "在前台诊断构建中做相机短帧归因和接收块对照" OFF)
option(SZPI_DISPLAY_CHECK "诊断桌面拖动、渲染与 SPI 送屏时序" OFF)
option(SZPI_PLATFORM_CHECK "诊断两轮送屏和应用中心安装启动" OFF)
option(SZPI_CAM_PRESENT_CHECK "诊断相机输出节拍和面板写入方向" OFF)
option(SZPI_CAM_24_CHECK "对照 GC0308 高帧率预览和日常时序" OFF)
option(SZPI_CAM_AUDIO_CHECK "比较相机空载和 TF 卡 WAV 播放并行" OFF)
option(SZPI_CAM_OPEN_CHECK "对照相机首帧、重开降档和拍照像素" OFF)
option(SZPI_CAM_FREEZE_CHECK "前台回归前比较冻结画面的停刷和重发" OFF)
option(SZPI_MOTION_CHART "相机关闭时的移动竖条光学对照" OFF)
if(SZPI_CAM_OPEN_CHECK AND (NOT SZPI_FOREGROUND_CHECK OR SZPI_CAMERA_CAPTURE_CHECK OR
                           SZPI_HOTPATH_CHECK OR SZPI_CAM_FREEZE_CHECK OR SZPI_DIRECTORY_CHECK OR
                           SZPI_PLATFORM_CHECK OR SZPI_CAM_PRESENT_CHECK OR SZPI_DISPLAY_CHECK OR
                           SZPI_UI_BENCH OR SZPI_BOARD_ENDURANCE))
    message(FATAL_ERROR "Camera open check requires the isolated foreground integration check")
endif()
if(SZPI_CAM_AUDIO_CHECK AND (NOT SZPI_CAM_PRESENT_CHECK OR NOT SZPI_CAM_24_CHECK OR
                            SZPI_MOTION_CHART OR SZPI_DIRECTORY_CHECK OR SZPI_PLATFORM_CHECK))
    message(FATAL_ERROR "Camera audio check requires the isolated 24 FPS presentation probe")
endif()
if(SZPI_CAM_PRESENT_CHECK AND (SZPI_DISPLAY_CHECK OR SZPI_UI_BENCH OR SZPI_FOREGROUND_CHECK OR SZPI_BOARD_ENDURANCE))
    message(FATAL_ERROR "Run camera presentation diagnostics separately")
endif()
option(SZPI_DISPLAY_FINAL "仅对比基线与准备交付的显示路径" OFF)
if(SZPI_DISPLAY_CHECK AND (SZPI_UI_BENCH OR SZPI_FOREGROUND_CHECK OR SZPI_BOARD_ENDURANCE))
    message(FATAL_ERROR "Run the display comparison separately from the other benchmarks")
endif()

option(SZPI_MEDIA_AUTOCHECK "Ready 后验证已有 TF 卡媒体的软件通路" OFF)
if(SZPI_MEDIA_AUTOCHECK)
    foreach(probe IN ITEMS SZPI_DIRECTORY_CHECK SZPI_HOTPATH_CHECK SZPI_CAMERA_RAW_PROBE
            SZPI_CAMERA_CAPTURE_CHECK SZPI_DISPLAY_CHECK SZPI_PLATFORM_CHECK
            SZPI_CAM_PRESENT_CHECK SZPI_CAM_24_CHECK SZPI_CAM_AUDIO_CHECK SZPI_CAM_OPEN_CHECK
            SZPI_CAM_FREEZE_CHECK SZPI_MOTION_CHART SZPI_DISPLAY_FINAL SZPI_FOREGROUND_CHECK
            SZPI_UI_BENCH SZPI_BOARD_ENDURANCE)
        if(${probe})
            message(FATAL_ERROR "Media autocheck requires an isolated diagnostic build")
        endif()
    endforeach()
endif()

# 五个目录各注册为一个组件，对应五层架构
set(EXTRA_COMPONENT_DIRS
    main/drivers main/peripherals main/services main/framework main/apps)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(szpi-esp32s3)

if(SZPI_OPT_HOT_SOURCES)
    foreach(source IN ITEMS main/apps/app_camera/app_camera.c main/peripherals/src/periph_lcd.c main/framework/src/fw_script.c)
        get_filename_component(layer "${source}" DIRECTORY)
        get_filename_component(layer "${layer}" DIRECTORY)
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/${source}" DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${layer}"
                     APPEND PROPERTY COMPILE_OPTIONS -O2)
    endforeach()
endif()

# 第三方组件编译告警降级
# 只处理组件管理器安装的组件（名形如 namespace__name），本项目各层保持严格编译：
# IDF 对各组件都用 -Wall -Werror -Wextra，这些诊断在 GCC 14/15 会把第三方旧 C 代码判错。
set(_managed_downgrade
    -Wno-error=incompatible-pointer-types
    -Wno-error=int-conversion
    -Wno-error=implicit-function-declaration
    -Wno-error=implicit-int
    -Wno-error=return-mismatch
    -Wno-error=unterminated-string-initialization
    -Wno-error=header-guard)

idf_build_get_property(_build_components BUILD_COMPONENTS)
foreach(_comp ${_build_components})
    if(_comp MATCHES "__")
        idf_component_get_property(_lib ${_comp} COMPONENT_LIB)
        if(TARGET ${_lib})
            # 无源文件的组件注册为 INTERFACE 库，不编译代码
            get_target_property(_lib_type ${_lib} TYPE)
            if(NOT _lib_type STREQUAL "INTERFACE_LIBRARY")
                target_compile_options(${_lib} PRIVATE ${_managed_downgrade})
            endif()
        endif()
    endif()
endforeach()

# esp_lvgl_port 的源文件在它自建的 lvgl_port_lib 里编译，不在组件库中
if(TARGET lvgl_port_lib)
    target_compile_options(lvgl_port_lib PRIVATE ${_managed_downgrade})
endif()

# 软件绘制占桌面滑动的主要 CPU 时间；其余组件保留工程的调试配置。
idf_component_get_property(_lvgl_lib lvgl__lvgl COMPONENT_LIB)
target_compile_options(${_lvgl_lib} PRIVATE -O2)
if(SZPI_DISPLAY_CHECK)
    target_sources(${_lvgl_lib} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tools/display_copy_check.c")
    target_link_options(${_lvgl_lib} INTERFACE "LINKER:--wrap=lv_memcpy")
endif()

# esp32-camera 2.2 的 HAL 会向外取整缓存失效范围；为 S3 的直接 DMA 帧保留独占缓存行。
if(CONFIG_IDF_TARGET_ESP32S3 AND CONFIG_CAMERA_PSRAM_DMA)
    idf_component_get_property(_camera_lib espressif__esp32-camera COMPONENT_LIB)
    target_sources(${_camera_lib} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/main/drivers/compat/camera_cache_align.c")
    target_link_options(${_camera_lib} INTERFACE "LINKER:--wrap=ll_cam_get_dma_align")
    target_sources(${_camera_lib} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/main/drivers/compat/camera_rx_block.c")
    target_compile_definitions(${_camera_lib} PRIVATE SZPI_CAMERA_RX_BLOCK=1)
    target_link_options(${_camera_lib} INTERFACE "LINKER:--wrap=ll_cam_deinit")
    if(SZPI_FOREGROUND_CHECK AND SZPI_CAMERA_CAPTURE_CHECK)
        include("${CMAKE_CURRENT_SOURCE_DIR}/main/drivers/compat/capture_session.cmake")
        target_compile_definitions(${_camera_lib} PRIVATE SZPI_CAMERA_CAPTURE_CHECK=1)
    endif()
endif()
