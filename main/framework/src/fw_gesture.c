/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Framework - 单指边缘手势状态机
 */
#include "fw_gesture.h"

static const char *TAG = "fw.gesture";

#define EDGE_SIDE_PX       10
#define EDGE_BOTTOM_PX     12
#define EDGE_TOP_PX        24
#define AXIS_REJECT_PX     14
#define REVERSE_REJECT_PX   8
#define CLAIM_MAX_MS       350
#define CONTACT_MAX_MS     900

static int32_t absolute(int32_t value)
{
    return value < 0 ? -value : value;
}

static bool enabled(fw_gesture_action_t action, const fw_gesture_context_t *ctx)
{
    if (ctx->blocked) return false;
    switch (action) {
    case FW_GESTURE_BACK: return ctx->side_back && !ctx->home_screen;
    case FW_GESTURE_HOME: return ctx->bottom_home && !ctx->home_screen;
    case FW_GESTURE_PULLDOWN: return ctx->home_pulldown && ctx->home_screen;
    default: return false;
    }
}

esp_err_t fw_gesture_feed(fw_gesture_t *state, fw_gesture_phase_t phase,
        int32_t x, int32_t y, uint32_t tick, const fw_gesture_context_t *ctx,
        fw_gesture_result_t *result)
{
    (void)TAG;
    if (!state || !ctx || !result || ctx->width <= 0 || ctx->height <= 0)
        return ESP_ERR_INVALID_ARG;
    *result = (fw_gesture_result_t){0};
    if (phase == FW_GESTURE_CANCEL) {
        result->consume = state->consuming;
        *state = (fw_gesture_t){0};
        return ESP_OK;
    }
    if (phase == FW_GESTURE_DOWN) {
        *state = (fw_gesture_t){.down = true, .start_x = x, .start_y = y, .started = tick};
        if (ctx->blocked || x < 0 || y < 0 || x >= ctx->width || y >= ctx->height)
            return ESP_OK;
        /* 顶部避开返回 / 主页按钮的扩展点击区；四角不参与底部导航。 */
        if (enabled(FW_GESTURE_PULLDOWN, ctx) && y < EDGE_TOP_PX &&
            x >= 96 && x < ctx->width - 12) {
            state->candidate = FW_GESTURE_PULLDOWN;
            state->direction = 1;
        } else if (enabled(FW_GESTURE_HOME, ctx) && y >= ctx->height - EDGE_BOTTOM_PX &&
                   x >= 16 && x < ctx->width - 16) {
            state->candidate = FW_GESTURE_HOME;
            state->direction = -1;
        } else if (enabled(FW_GESTURE_BACK, ctx) && y >= 40 && y < ctx->height - 20 &&
                   (x < EDGE_SIDE_PX || x >= ctx->width - EDGE_SIDE_PX)) {
            state->candidate = FW_GESTURE_BACK;
            state->direction = x < EDGE_SIDE_PX ? 1 : -1;
        }
        return ESP_OK;
    }
    if (!state->down) return ESP_OK;

    result->consume = state->consuming;
    const uint32_t elapsed = tick - state->started;
    const bool horizontal = state->candidate == FW_GESTURE_BACK;
    const int32_t primary = (horizontal ? x - state->start_x : y - state->start_y) * state->direction;
    const int32_t cross = absolute(horizontal ? y - state->start_y : x - state->start_x);
    const int32_t threshold = state->candidate == FW_GESTURE_PULLDOWN ? 40 : 48;

    if (!enabled(state->candidate, ctx) || elapsed > CONTACT_MAX_MS ||
        (!state->consuming && elapsed > CLAIM_MAX_MS) ||
        primary < -REVERSE_REJECT_PX ||
        (cross >= AXIS_REJECT_PX && cross * 2 > primary) ||
        (state->consuming && primary < state->furthest - 12)) {
        state->candidate = FW_GESTURE_NONE;
    }
    if (state->candidate != FW_GESTURE_NONE && primary >= threshold && primary >= cross * 2) {
        state->consuming = true;
        result->consume = true;
        if (primary > state->furthest) state->furthest = primary;
    }
    if (phase == FW_GESTURE_UP) {
        if (state->consuming && state->candidate != FW_GESTURE_NONE && primary >= threshold)
            result->action = state->candidate;
        *state = (fw_gesture_t){0};
    }
    return ESP_OK;
}
