/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Apps - Common
 */

#pragma once

#include "fw_ui.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 注册所有内置 App
 *
 * 依赖 fw_app_mgr_init() 已完成。
 */
void app_register_all(void);

/* App 的确认框随根屏离开而关闭，全局电源和配对弹窗另由框架管理。 */
void app_dialog(lv_obj_t *root, const char *title, const char *msg,
                fw_dialog_btn_t buttons, fw_dialog_cb_t cb, void *user);

#ifdef __cplusplus
}
#endif
