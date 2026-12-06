#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"
#include "periph_touch.h"
#include "periph_button.h"
#include "svc_settings.h"
#include "svc_power.h"
#include "svc_event_bus.h"

#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_RETURN_ON_ERROR(expr, tag, msg) do { int err = (expr); if (err) return err; } while (0)
#define ESP_RETURN_ON_FALSE(expr, err, tag, msg) do { if (!(expr)) return err; } while (0)
typedef void *esp_lcd_touch_handle_t;
typedef struct { uint16_t x, y; } esp_lcd_touch_point_data_t;
typedef void *TaskHandle_t;
typedef void *SemaphoreHandle_t;
typedef int BaseType_t;
#define pdTRUE 1
#define pdPASS 1
#define portMAX_DELAY 0xffffffff
#define pdMS_TO_TICKS(ms) ((ms)/10)
#define LVGL_PORT_EVENT_USER 128
int64_t esp_timer_get_time(void);
lv_display_t *periph_lcd_get_disp(void);
esp_err_t drv_ft6336_get_touch_handle(esp_lcd_touch_handle_t *out);
esp_err_t esp_lcd_touch_read_data(esp_lcd_touch_handle_t handle);
esp_err_t esp_lcd_touch_get_data(esp_lcd_touch_handle_t handle, esp_lcd_touch_point_data_t *pts,
                                uint8_t *cnt, int max);
int lvgl_port_lock(unsigned ms);
void lvgl_port_unlock(void);
int lvgl_port_task_wake(unsigned event, void *param);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
int xSemaphoreTake(SemaphoreHandle_t mutex, unsigned timeout);
void xSemaphoreGive(SemaphoreHandle_t mutex);
void vSemaphoreDelete(SemaphoreHandle_t mutex);
int xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, unsigned stack, void *arg,
                            unsigned priority, TaskHandle_t *handle, int core);
void vTaskDelay(unsigned ticks);
bool fw_script_owns_screen(void);
esp_err_t svc_audio_set_volume(uint8_t value);
uint8_t svc_audio_get_volume(void);
esp_err_t svc_audio_set_mute(bool muted);
bool svc_audio_get_mute(void);

/* NVS 桩只替换介质；键名、缺省、校验和提交路径使用生产 svc_settings。 */
typedef int nvs_handle_t;
#define NVS_READONLY 0
#define NVS_READWRITE 1
esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *handle);
void nvs_close(nvs_handle_t handle);
esp_err_t nvs_commit(nvs_handle_t handle);
esp_err_t nvs_get_u8(nvs_handle_t handle, const char *key, uint8_t *value);
esp_err_t nvs_set_u8(nvs_handle_t handle, const char *key, uint8_t value);
esp_err_t nvs_get_i32(nvs_handle_t handle, const char *key, int32_t *value);
esp_err_t nvs_set_i32(nvs_handle_t handle, const char *key, int32_t value);
esp_err_t nvs_get_u32(nvs_handle_t handle, const char *key, uint32_t *value);
esp_err_t nvs_set_u32(nvs_handle_t handle, const char *key, uint32_t value);
esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *value, size_t *len);
esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *value, size_t *len);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t len);
esp_err_t nvs_flash_erase(void);
esp_err_t nvs_flash_init(void);
size_t strlcpy(char *dest, const char *source, size_t len);
