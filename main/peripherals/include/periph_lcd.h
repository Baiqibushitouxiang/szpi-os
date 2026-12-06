/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Peripherals - LCD（LVGL display 集成 + 亮度）
 * 亮度的持久化由 Services 层 svc_power 负责。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 LCD + LVGL display
 */
esp_err_t periph_lcd_init(void);

/**
 * @brief 获取 LVGL display 对象（给 framework）—— 唯一向 Framework 暴露的 LVGL 对象
 */
lv_display_t *periph_lcd_get_disp(void);

typedef struct {
    uint32_t failures;
    uint32_t max_copy_us;
    uint32_t max_spi_us;
#ifdef SZPI_DISPLAY_CHECK
    uint32_t direct_hits;
    uint32_t direct_fallbacks;
#endif
} periph_lcd_stats_t;
/* 由持有 LVGL 锁的调用方读取。 */
periph_lcd_stats_t periph_lcd_get_stats(void);

#ifdef SZPI_DISPLAY_CHECK
/** 0 为历史分条基线，1 为日常单窗口内部 DMA。2 仅用于实验镜像，相机运行时禁用。 */
esp_err_t periph_lcd_set_bench_mode(unsigned mode);
#endif
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
/** 启动相机前排空并禁止实验直传，关机或启动失败后解除。 */
esp_err_t periph_lcd_bench_camera_begin(void);
void periph_lcd_bench_camera_end(void);
#endif

/**
 * @brief 设置亮度 0-100（持久化由 svc_power 负责）
 */
esp_err_t periph_lcd_set_brightness(uint8_t percent);

/**
 * @brief 获取当前亮度
 */
uint8_t periph_lcd_get_brightness(void);

/**
 * @brief 背光开关
 */
esp_err_t periph_lcd_set_backlight(bool on);

#ifdef __cplusplus
}
#endif
