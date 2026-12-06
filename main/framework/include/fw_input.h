/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Framework - Input
 *
 * 全局输入路由：BOOT 键、主页下拉快捷栏、侧边返回与底部上滑主页。
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "svc_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化输入路由（回调驱动，不新增轮询）
 */
esp_err_t fw_input_init(void);

/* 设置成功提交 NVS 后才更新输入策略；重新进入 App 时读取当前真实值。 */
esp_err_t fw_input_get_gesture_enabled(svc_settings_gesture_t gesture, bool *enabled);
esp_err_t fw_input_set_gesture_enabled(svc_settings_gesture_t gesture, bool enabled);

/* 主题重建前取消待执行导航，关闭快捷栏与提示并解除旧屏事件绑定。 */
esp_err_t fw_input_rebuild(void);

#ifdef __cplusplus
}
#endif
