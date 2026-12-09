/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Apps - Common（App 注册入口）
 *
 * 集中登记所有内置 App。新增 App 时：建 app_<name>/ 目录、在 apps/CMakeLists.txt
 * 的 SRC_DIRS / INCLUDE_DIRS 里登记，再在这里注册。
 *
 * 注册顺序 = 桌面网格顺序（脚本管理、时钟、日历、天气、Wi-Fi、蓝牙 BLE、显示、
 * 声音、文件管理、文本编辑、计算器、下载器、音乐、录音机、相机、图库、秒表、
 * 计时器、姿态仪、性能监控、系统日志、关于本机、对弈钟、阅读器）。
 * Home 排在最前，但它自己不出现在网格里。
 */

#include "app_common.h"
#include "fw_common.h"
#include "app_home.h"
#include "app_scripts.h"
#include "app_clock.h"
#include "app_calendar.h"
#include "app_weather.h"
#include "app_wifi.h"
#include "app_bt.h"
#include "app_display.h"
#include "app_sound.h"
#include "app_file.h"
#include "app_editor.h"
#include "app_calc.h"
#include "app_download.h"
#include "app_music.h"
#include "app_recorder.h"
#include "app_camera.h"
#include "app_image.h"
#include "app_video.h"
#include "app_stopwatch.h"
#include "app_timer.h"
#include "app_imu.h"
#include "app_perf.h"
#include "app_log.h"
#include "app_about.h"
#include "app_chess_clock.h"
#include "app_reader.h"
#include "app_catalog.h"
#include "app_settings.h"
#include "esp_log.h"

static const char *TAG = "app.registry";

static lv_obj_t *s_dialog;
static lv_obj_t *s_dialog_owner;

static void dismiss_dialog(lv_event_t *e)
{
    if (s_dialog && s_dialog_owner == lv_event_get_target(e)) lv_obj_delete(s_dialog);
}

void app_dialog(lv_obj_t *root, const char *title, const char *msg,
                fw_dialog_btn_t buttons, fw_dialog_cb_t cb, void *user)
{
    lv_obj_t *dialog = fw_ui_dialog(NULL, title, msg, buttons, cb, user);
    if (!dialog) return;
    s_dialog = dialog;
    lv_obj_null_on_delete(&s_dialog);
    s_dialog_owner = root;
    lv_obj_remove_event_cb(root, dismiss_dialog);
    lv_obj_add_event_cb(root, dismiss_dialog, LV_EVENT_SCREEN_UNLOAD_START, NULL);
}

void app_register_all(void)
{
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_home_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_scripts_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_clock_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_calendar_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_weather_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_wifi_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_bt_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_display_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_sound_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_file_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_editor_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_calc_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_download_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_music_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_recorder_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_camera_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_image_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_video_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_stopwatch_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_timer_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_imu_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_perf_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_log_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_about_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_chess_clock_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_reader_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_catalog_desc));
    ESP_ERROR_CHECK(fw_app_mgr_register(&app_settings_desc));

    ESP_LOGI(TAG, "registered %u apps", (unsigned)fw_app_mgr_count());
}
