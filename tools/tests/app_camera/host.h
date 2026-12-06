#pragma once
#include "lvgl.h"
#include "svc_camera.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    const char *name, *title;
    const lv_image_dsc_t *icon;
    void *(*on_create)(void);
    void (*on_start)(void *), (*on_pause)(void *), (*on_resume)(void *), (*on_destroy)(void *);
} fw_app_desc_t;
enum { FW_STATUSBAR_H=28, pdTRUE=1, pdPASS=1, MALLOC_CAP_SPIRAM=1, MALLOC_CAP_8BIT=2, LVGL_PORT_EVENT_DISPLAY=1 };
typedef void *TaskHandle_t;
extern const fw_app_desc_t app_camera_desc;
extern const lv_image_dsc_t icon_ui_camera, icon_ui_refresh, icon_home_camera;
lv_obj_t *fw_ui_page(lv_obj_t **body);
lv_obj_t *fw_ui_icon_btn(lv_obj_t *, const lv_image_dsc_t *, const char *, int32_t, lv_event_cb_t, void *);
lv_obj_t *fw_ui_toast(const char *, uint32_t);
void lvgl_port_lock(unsigned);
void lvgl_port_unlock(void);
void lvgl_port_task_wake(unsigned, lv_display_t *);
void *heap_caps_malloc(size_t,unsigned);
void *heap_caps_calloc(size_t,size_t,unsigned);
void heap_caps_free(void *);
int xTaskCreate(void (*fn)(void *), const char *name, unsigned stack, void *arg, unsigned pri, TaskHandle_t *task);
void vTaskDelete(TaskHandle_t);
void xTaskNotifyGive(TaskHandle_t);
bool svc_time_is_synced(void);
int64_t svc_time_now(void);
int64_t esp_timer_get_time(void);
#define vTaskDelay(t) ((void)(t))
#define ulTaskNotifyTake(clear,t) ((void)(t))
#define pdMS_TO_TICKS(t) (t)
#define ESP_LOGI(tag,...) ((void)(tag))
#define ESP_LOGW ESP_LOGI
#ifdef __cplusplus
}
#endif
