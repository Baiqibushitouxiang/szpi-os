/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Framework - 单指边缘手势识别器（无任务、定时器或 LVGL 对象）
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    FW_GESTURE_DOWN, FW_GESTURE_MOVE, FW_GESTURE_UP, FW_GESTURE_CANCEL,
} fw_gesture_phase_t;

typedef enum {
    FW_GESTURE_NONE, FW_GESTURE_BACK, FW_GESTURE_HOME, FW_GESTURE_PULLDOWN,
} fw_gesture_action_t;

typedef struct {
    int32_t width, height;
    bool home_screen, blocked;
    bool side_back, bottom_home, home_pulldown;
} fw_gesture_context_t;

typedef struct {
    fw_gesture_action_t candidate;
    int32_t start_x, start_y, direction, furthest;
    uint32_t started;
    bool down, consuming;
} fw_gesture_t;

typedef struct {
    bool consume;
    fw_gesture_action_t action;
} fw_gesture_result_t;

/* DOWN 始终透传；达到方向与距离阈值后才接管，并消费到真实 UP。
 * 被取消的已接管手势继续吞到 UP，避免在新页面重新形成点击。 */
esp_err_t fw_gesture_feed(fw_gesture_t *state, fw_gesture_phase_t phase,
        int32_t x, int32_t y, uint32_t tick, const fw_gesture_context_t *context,
        fw_gesture_result_t *result);
