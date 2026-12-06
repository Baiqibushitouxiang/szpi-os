/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Apps - 可持久化的系统手势开关
 */
#include "app_settings.h"
#include "fw_common.h"
#include "fw_icons.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"

static const char *TAG = "app.settings";
static lv_obj_t *s_rows[SVC_SETTINGS_GESTURE_COUNT];

static void settings_show(void *context)
{
    (void)context;
    lvgl_port_lock(0);
    for (unsigned i = 0; i < SVC_SETTINGS_GESTURE_COUNT; ++i) {
        bool enabled = true;
        if (s_rows[i] && fw_input_get_gesture_enabled((svc_settings_gesture_t)i, &enabled) == ESP_OK)
            fw_ui_row_btn_value(s_rows[i], enabled ? "开" : "关");
    }
    lvgl_port_unlock();
}

static void toggle(lv_event_t *event)
{
    svc_settings_gesture_t gesture = (svc_settings_gesture_t)(uintptr_t)lv_event_get_user_data(event);
    bool enabled = true;
    if (fw_input_get_gesture_enabled(gesture, &enabled) != ESP_OK) return;
    esp_err_t err = fw_input_set_gesture_enabled(gesture, !enabled);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "gesture setting save failed: %s", esp_err_to_name(err));
        fw_ui_toast("设置保存失败", 1800);
    }
    settings_show(NULL);
}

static void *settings_create(void)
{
    lvgl_port_lock(0);
    lv_obj_t *body;
    lv_obj_t *root = fw_ui_page(&body);
    lv_obj_set_scrollable(body, false);
    lv_obj_t *hint = lv_label_create(body);
    lv_label_set_text(hint, "从屏幕边缘开始滑动\n主页下拉可调亮度和音量");
    lv_obj_set_width(hint, lv_pct(100));
    lv_obj_set_style_text_font(hint, fw_asset_font_cn(), 0);
    lv_obj_set_style_text_color(hint, fw_theme_color_text_secondary(), 0);
    lv_obj_t *group = fw_ui_group(body);
    s_rows[SVC_SETTINGS_GESTURE_PULLDOWN] = fw_ui_row_btn_img(group, &icon_ui_download,
            "主页下拉快捷栏", toggle, (void *)(uintptr_t)SVC_SETTINGS_GESTURE_PULLDOWN);
    s_rows[SVC_SETTINGS_GESTURE_BACK] = fw_ui_row_btn_img(group, &icon_ui_back,
            "侧边内滑返回", toggle, (void *)(uintptr_t)SVC_SETTINGS_GESTURE_BACK);
    s_rows[SVC_SETTINGS_GESTURE_HOME] = fw_ui_row_btn_img(group, &icon_ui_home,
            "底部上滑主页", toggle, (void *)(uintptr_t)SVC_SETTINGS_GESTURE_HOME);
    fw_ui_group_end(group);
    settings_show(NULL);
    lvgl_port_unlock();
    ESP_LOGI(TAG, "created");
    return root;
}

static void settings_destroy(void *context)
{
    lvgl_port_lock(0);
    for (unsigned i = 0; i < SVC_SETTINGS_GESTURE_COUNT; ++i) s_rows[i] = NULL;
    if (context) lv_obj_delete(context);
    lvgl_port_unlock();
}

const fw_app_desc_t app_settings_desc = {
    .name = "Settings",
    .title = "交互设置",
    .icon = &icon_home_display,
    .on_create = settings_create,
    .on_start = settings_show,
    .on_resume = settings_show,
    .on_destroy = settings_destroy,
    .release_on_pause = true,
};
