/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Peripherals - 触摸（FT6336，单点）
 *
 * FT6336 为单点触摸；本层交付坐标样本，上层负责单指手势策略。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 触摸点（FT6336 为单点）
 */
typedef struct {
    uint16_t x;
    uint16_t y;
    bool pressed;
} periph_touch_point_t;

/**
 * @brief 触摸事件类型
 */
typedef enum {
    PERIPH_TOUCH_EVT_PRESS,       // 按下
    PERIPH_TOUCH_EVT_RELEASE,     // 抬起
    PERIPH_TOUCH_EVT_TAP,         // 点击
    PERIPH_TOUCH_EVT_LONG_PRESS,  // 长按
} periph_touch_evt_t;

/**
 * @brief 触摸事件回调
 */
typedef void (*periph_touch_cb_t)(periph_touch_evt_t evt, const periph_touch_point_t *pt, void *user);

/**
 * @brief 初始化触摸
 */
esp_err_t periph_touch_init(void);
int64_t periph_touch_consumed_us(void);

/* 累计计数。时延从硬件样本读取结束到 LVGL read_cb 取出，单位为微秒。 */
typedef struct {
    uint32_t dispatched, coalesced, wakeups, cancellations, overflows, high_water;
    int64_t last_latency_us, max_latency_us;
} periph_touch_stats_t;
periph_touch_stats_t periph_touch_get_stats(void);

/**
 * @brief 注册触摸事件回调（回调在触摸扫描任务中执行，不可阻塞）
 */
esp_err_t periph_touch_register_callback(periph_touch_cb_t cb, void *user);

/* 原始接触序列；CANCEL 表示溢出、读失败、唤醒吞手或输入设备重置。 */
typedef enum {
    PERIPH_TOUCH_SAMPLE_DOWN,
    PERIPH_TOUCH_SAMPLE_MOVE,
    PERIPH_TOUCH_SAMPLE_UP,
    PERIPH_TOUCH_SAMPLE_CANCEL,
} periph_touch_sample_kind_t;

/* 过滤器在 LVGL 任务、已持 LVGL 锁且未持触摸数据锁时执行。
 * 返回 true 会取消当前控件的按下，不产生点击；上层须一直消费到 UP/CANCEL。
 * DOWN 默认应透传；本接口不替代扫描任务中的活动检测回调。 */
typedef bool (*periph_touch_sample_filter_t)(periph_touch_sample_kind_t kind,
        const periph_touch_point_t *point, uint32_t tick, void *user);
esp_err_t periph_touch_set_sample_filter(periph_touch_sample_filter_t filter, void *user);

/**
 * @brief 丢弃下一次触摸（含当前这次，直到抬手）
 *
 * 熄屏后由 svc_power 调用：这一整次触摸只用于唤醒，不写进 LVGL 的输入缓存，
 * 保留原始按下 / 抬起回调用于活动检测，吞掉点击和长按。抬手后自动恢复正常。
 */
esp_err_t periph_touch_drop_next_gesture(void);

#ifdef __cplusplus
}
#endif
