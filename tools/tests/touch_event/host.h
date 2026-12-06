#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "lvgl.h"

typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM };
#include "periph_touch.h"

#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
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
