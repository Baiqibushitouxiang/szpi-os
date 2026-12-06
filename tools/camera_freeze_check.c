/* 同一帧与同一相机会话，仅切换是否重新写屏。标签更新后留稳定观察窗口。 */
#include "fw_app_mgr.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "svc_power.h"
#include "svc_camera.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

extern void app_camera_freeze(int state);
static const char *TAG = "check.freeze";

void camera_freeze_check(void)
{
    svc_power_wake();
    if (fw_app_mgr_launch("Camera") != ESP_OK) return;
    for (unsigned i = 0; i < 40 && !svc_camera_is_open(); ++i)
        vTaskDelay(pdMS_TO_TICKS(50));
    vTaskDelay(pdMS_TO_TICKS(800));
    static const char *const labels[] = {"A: LIVE", "B: HOLD", "C: REWRITE", "D: LIVE"};
    static const int modes[] = {0,1,2,0};
    lvgl_port_lock(0);
    lv_obj_t *label = lv_label_create(lv_layer_top());
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 2);
    lv_obj_set_style_bg_color(label, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(label, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lvgl_port_unlock();
    for (unsigned i = 0; i < 4 && fw_app_mgr_is_foreground("Camera"); ++i) {
        lvgl_port_lock(0);
        app_camera_freeze(modes[i]);
        lv_label_set_text(label, labels[i]);
        lvgl_port_unlock();
        svc_power_wake();
        ESP_LOGI(TAG, "%s", labels[i]);
        vTaskDelay(pdMS_TO_TICKS(12000));
    }
    lvgl_port_lock(0);
    app_camera_freeze(0);
    lv_obj_delete(label);
    lvgl_port_unlock();
    fw_app_mgr_back_to_home();
    for (unsigned i = 0; i < 100 && xTaskGetHandle("app_cam_prev"); ++i)
        vTaskDelay(pdMS_TO_TICKS(50));
}
