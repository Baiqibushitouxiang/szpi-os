/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Framework - BOOT 键与可配置的单指边缘导航
 */
#include "fw_common.h"
#include "fw_gesture.h"
#include "periph_button.h"
#include "periph_touch.h"
#include "svc_common.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include <stdio.h>

static const char *TAG = "fw.input";

static bool s_enabled[SVC_SETTINGS_GESTURE_COUNT] = {true, true, true};
static fw_gesture_t s_gesture;
static bool s_swallow_contact;
static lv_obj_t *s_watched_screen;
static lv_obj_t *s_quick_scrim, *s_brightness, *s_volume;
static fw_gesture_action_t s_pending_action;
static lv_obj_t *s_pending_screen;

static void quick_close_locked(void)
{
    if (!s_quick_scrim) return;
    lv_obj_t *old = s_quick_scrim;
    s_quick_scrim = s_brightness = s_volume = NULL;
    lv_obj_set_hidden(old, true);
    lv_obj_delete_async(old);
}

static void screen_event(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code != LV_EVENT_SCREEN_UNLOAD_START && code != LV_EVENT_DELETE) return;
    s_gesture.candidate = FW_GESTURE_NONE;
    s_swallow_contact |= s_gesture.down;
    s_pending_action = FW_GESTURE_NONE;
    s_pending_screen = NULL;
    quick_close_locked();
    if (code == LV_EVENT_DELETE) s_watched_screen = NULL;
}

static void watch_screen(lv_obj_t *screen)
{
    if (s_watched_screen == screen) return;
    if (s_watched_screen) lv_obj_remove_event_cb(s_watched_screen, screen_event);
    s_watched_screen = screen;
    if (screen) lv_obj_add_event_cb(screen, screen_event, LV_EVENT_ALL, NULL);
}

/* 统一对话框之外，配对输码等 App 自建全屏浮层也保留模态语义。 */
static bool modal_blocking(void)
{
    if (fw_ui_modal_active()) return true;
    lv_obj_t *top = lv_layer_top();
    const int32_t width = lv_display_get_horizontal_resolution(lv_display_get_default());
    const int32_t height = lv_display_get_vertical_resolution(lv_display_get_default());
    for (uint32_t i = 0; i < lv_obj_get_child_count(top); ++i) {
        lv_obj_t *child = lv_obj_get_child(top, (int32_t)i);
        if (child != s_quick_scrim && !lv_obj_is_hidden(child) && lv_obj_is_clickable(child) &&
            lv_obj_get_width(child) >= width && lv_obj_get_height(child) >= height - FW_STATUSBAR_H)
            return true;
    }
    return false;
}

static bool actual_home(void)
{
    return !fw_script_owns_screen() && fw_app_mgr_is_home_screen();
}

static void quick_value(lv_obj_t *slider, unsigned value)
{
    char text[12];
    snprintf(text, sizeof(text), "%u%%", value);
    fw_ui_slider_row_value(slider, text);
}

static void brightness_changed(lv_event_t *event)
{
    lv_obj_t *slider = lv_event_get_target(event);
    const uint8_t value = (uint8_t)lv_slider_get_value(slider);
    if (svc_power_set_brightness(value) == ESP_OK) quick_value(slider, value);
}

static void volume_changed(lv_event_t *event)
{
    lv_obj_t *slider = lv_event_get_target(event);
    const uint8_t value = (uint8_t)lv_slider_get_value(slider);
    /* 与声音 App 一致：拖到非零音量时取消静音，复用服务的持久化消抖。 */
    if (value > 0 && svc_audio_get_mute()) svc_audio_set_mute(false);
    if (svc_audio_set_volume(value) == ESP_OK) quick_value(slider, value);
}

static void quick_close_event(lv_event_t *event)
{
    if (lv_event_get_target(event) == s_quick_scrim || lv_event_get_user_data(event))
        quick_close_locked();
}

static void quick_deleted(lv_event_t *event)
{
    if (lv_event_get_target(event) == s_quick_scrim)
        s_quick_scrim = s_brightness = s_volume = NULL;
}

static void quick_open(void)
{
    if (s_quick_scrim || !actual_home() || modal_blocking() ||
        !s_enabled[SVC_SETTINGS_GESTURE_PULLDOWN]) return;
    watch_screen(lv_screen_active());
    lv_obj_set_clickable(lv_layer_top(), false);
    s_quick_scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_quick_scrim, lv_pct(100), lv_pct(100));
    lv_obj_set_pos(s_quick_scrim, 0, 0);
    lv_obj_set_scrollable(s_quick_scrim, false);
    lv_obj_set_clickable(s_quick_scrim, true);
    lv_obj_set_style_bg_color(s_quick_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_quick_scrim, LV_OPA_30, 0);
    lv_obj_set_style_border_width(s_quick_scrim, 0, 0);
    lv_obj_set_style_radius(s_quick_scrim, 0, 0);
    lv_obj_set_style_pad_all(s_quick_scrim, 0, 0);
    lv_obj_add_event_cb(s_quick_scrim, quick_close_event, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(s_quick_scrim, quick_deleted, LV_EVENT_DELETE, NULL);

    lv_obj_t *card = fw_ui_group(s_quick_scrim);
    lv_obj_set_width(card, lv_pct(95));
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, FW_STATUSBAR_H + 4);
    lv_obj_set_style_pad_top(card, 4, 0);
    lv_obj_t *header = lv_obj_create(card);
    lv_obj_set_size(header, lv_pct(100), 28);
    lv_obj_set_scrollable(header, false);
    lv_obj_set_clickable(header, false);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "快捷设置");
    lv_obj_set_style_text_font(title, fw_asset_font_cn_large(), 0);
    lv_obj_set_style_text_color(title, fw_theme_color_text_primary(), 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_t *close = fw_ui_icon_btn(header, &icon_ui_up, "收起", 70,
                                    quick_close_event, (void *)1);
    lv_obj_align(close, LV_ALIGN_RIGHT_MID, -4, 0);
    s_brightness = fw_ui_slider_row(card, &icon_ui_sun, "亮度", 10, 100,
                                  svc_power_get_brightness(), brightness_changed, NULL);
    quick_value(s_brightness, svc_power_get_brightness());
    s_volume = fw_ui_slider_row(card, &icon_ui_speaker, "音量", 0, 100,
                              svc_audio_get_volume(), volume_changed, NULL);
    quick_value(s_volume, svc_audio_get_volume());
    fw_ui_group_end(card);
}

static void dispatch_action(void *unused)
{
    (void)unused;
    fw_gesture_action_t action = s_pending_action;
    lv_obj_t *screen = s_pending_screen;
    s_pending_action = FW_GESTURE_NONE;
    s_pending_screen = NULL;
    if (screen != lv_screen_active() || svc_power_is_sleeping() || modal_blocking()) return;
    switch (action) {
    case FW_GESTURE_BACK:
        if (s_enabled[SVC_SETTINGS_GESTURE_BACK]) fw_app_mgr_back();
        break;
    case FW_GESTURE_HOME:
        if (s_enabled[SVC_SETTINGS_GESTURE_HOME]) fw_app_mgr_back_to_home();
        break;
    case FW_GESTURE_PULLDOWN:
        quick_open();
        break;
    default: break;
    }
}

static bool touch_sample(periph_touch_sample_kind_t kind, const periph_touch_point_t *point,
                         uint32_t tick, void *user)
{
    (void)user;
    if (kind == PERIPH_TOUCH_SAMPLE_DOWN) {
        fw_ui_toast_dismiss();
        /* 新浮层首帧绘制前也必须按当前布局命中，避免模态刚出现时穿透一次。 */
        lv_obj_update_layout(lv_layer_top());
        watch_screen(lv_screen_active());
        s_swallow_contact = s_pending_action != FW_GESTURE_NONE || svc_power_is_sleeping();
    }
    fw_gesture_context_t context = {
        .width = lv_display_get_horizontal_resolution(lv_display_get_default()),
        .height = lv_display_get_vertical_resolution(lv_display_get_default()),
        .home_screen = actual_home(),
        .blocked = s_swallow_contact || s_quick_scrim || modal_blocking() ||
                   svc_power_is_sleeping() || s_watched_screen != lv_screen_active(),
        .side_back = s_enabled[SVC_SETTINGS_GESTURE_BACK],
        .bottom_home = s_enabled[SVC_SETTINGS_GESTURE_HOME],
        .home_pulldown = s_enabled[SVC_SETTINGS_GESTURE_PULLDOWN],
    };
    const fw_gesture_phase_t phases[] = {
        FW_GESTURE_DOWN, FW_GESTURE_MOVE, FW_GESTURE_UP, FW_GESTURE_CANCEL,
    };
    fw_gesture_result_t result;
    fw_gesture_feed(&s_gesture, phases[kind], point->x, point->y, tick, &context, &result);
    bool consume = result.consume || s_swallow_contact;
    if (kind == PERIPH_TOUCH_SAMPLE_CANCEL || kind == PERIPH_TOUCH_SAMPLE_UP)
        s_swallow_contact = false;
    if (result.action != FW_GESTURE_NONE && s_pending_action == FW_GESTURE_NONE) {
        s_pending_action = result.action;
        s_pending_screen = lv_screen_active();
        if (lv_async_call(dispatch_action, NULL) != LV_RESULT_OK) {
            s_pending_action = FW_GESTURE_NONE;
            s_pending_screen = NULL;
            ESP_LOGW(TAG, "navigation dispatch allocation failed");
        }
    }
    return consume;
}

esp_err_t fw_input_get_gesture_enabled(svc_settings_gesture_t gesture, bool *enabled)
{
    if ((unsigned)gesture >= SVC_SETTINGS_GESTURE_COUNT || !enabled) return ESP_ERR_INVALID_ARG;
    lvgl_port_lock(0);
    *enabled = s_enabled[gesture];
    lvgl_port_unlock();
    return ESP_OK;
}

esp_err_t fw_input_set_gesture_enabled(svc_settings_gesture_t gesture, bool enabled)
{
    if ((unsigned)gesture >= SVC_SETTINGS_GESTURE_COUNT) return ESP_ERR_INVALID_ARG;
    lvgl_port_lock(0);
    esp_err_t err = ESP_OK;
    if (s_enabled[gesture] != enabled) {
        err = svc_settings_set_gesture(gesture, enabled);
        if (err == ESP_OK) {
            s_enabled[gesture] = enabled;
            s_gesture.candidate = FW_GESTURE_NONE;
            s_pending_action = FW_GESTURE_NONE;
            if (gesture == SVC_SETTINGS_GESTURE_PULLDOWN && !enabled) quick_close_locked();
        }
    }
    lvgl_port_unlock();
    return err;
}

esp_err_t fw_input_rebuild(void)
{
    lvgl_port_lock(0);
    s_gesture.candidate = FW_GESTURE_NONE;
    s_swallow_contact |= s_gesture.down;
    s_pending_action = FW_GESTURE_NONE;
    s_pending_screen = NULL;
    lv_async_call_cancel(dispatch_action, NULL);
    quick_close_locked();
    fw_ui_toast_dismiss();
    watch_screen(NULL);
    lvgl_port_unlock();
    return ESP_OK;
}

static void power_menu_cb(fw_dialog_btn_t button, void *user)
{
    (void)user;
    if (button == FW_DIALOG_BTN_SHUTDOWN) svc_power_request_shutdown();
    else if (button == FW_DIALOG_BTN_REBOOT) svc_power_request_reboot();
}

static void key_cb(periph_button_evt_t event, void *user)
{
    (void)user;
    if (svc_power_is_sleeping()) {
        svc_power_wake();
        return;
    }
    lvgl_port_lock(0);
    const bool had_quick_panel = s_quick_scrim != NULL;
    quick_close_locked();
    lvgl_port_unlock();
    if (had_quick_panel && event == PERIPH_BTN_EVT_CLICK) return;
    const uint8_t code = (uint8_t)event;
    svc_event_bus_publish(SVC_EVENT_KEY, &code, sizeof(code));
    switch (event) {
    case PERIPH_BTN_EVT_CLICK: fw_app_mgr_back(); break;
    case PERIPH_BTN_EVT_DOUBLE_CLICK: fw_app_mgr_back_to_home(); break;
    case PERIPH_BTN_EVT_LONG_PRESS:
        if (!fw_ui_dialog(NULL, "电源", "请选择操作",
                          FW_DIALOG_BTN_SHUTDOWN | FW_DIALOG_BTN_REBOOT | FW_DIALOG_BTN_CANCEL,
                          power_menu_cb, NULL)) ESP_LOGW(TAG, "power menu not shown");
        break;
    default: break;
    }
}

esp_err_t fw_input_init(void)
{
    for (unsigned i = 0; i < SVC_SETTINGS_GESTURE_COUNT; ++i) {
        esp_err_t err = svc_settings_get_gesture((svc_settings_gesture_t)i, &s_enabled[i]);
        if (err != ESP_OK) ESP_LOGW(TAG, "gesture setting %u load failed: %s", i, esp_err_to_name(err));
    }
    esp_err_t err = periph_button_register_callback(key_cb, NULL);
    if (err == ESP_OK) err = periph_touch_set_sample_filter(touch_sample, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "input callback registration failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "initialized");
    return ESP_OK;
}
