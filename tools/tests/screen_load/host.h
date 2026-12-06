#pragma once
#include "lvgl.h"
#include <stdlib.h>
#include <stdint.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM,
       DRV_LCD_H_RES=320, DRV_LCD_V_RES=240, MALLOC_CAP_SPIRAM=1, MALLOC_CAP_8BIT=2,
       MALLOC_CAP_INTERNAL=4, LCD_CMD_CASET=0x2a, LCD_CMD_RASET=0x2b, LCD_CMD_RAMWR=0x2c };
typedef struct esp_lcd_panel_io_t esp_lcd_panel_io_t;
typedef esp_lcd_panel_io_t *esp_lcd_panel_io_handle_t;
typedef void *esp_lcd_panel_handle_t;
struct esp_lcd_panel_io_t {
    esp_err_t (*tx_param)(esp_lcd_panel_io_t *, int, const void *, size_t);
    esp_err_t (*tx_color)(esp_lcd_panel_io_t *, int, const void *, size_t);
};
typedef struct { int unused; } esp_lcd_panel_io_callbacks_t;
typedef struct { int task_stack; } lvgl_port_cfg_t;
typedef struct {
    esp_lcd_panel_io_t *io_handle;
    void *panel_handle;
    int buffer_size, double_buffer, hres, vres, monochrome;
    struct { bool swap_xy, mirror_x, mirror_y; } rotation;
    struct { bool buff_dma, buff_spiram; } flags;
} lvgl_port_display_cfg_t;
esp_err_t drv_st7789_begin_window(int x1, int y1, int x2, int y2);
esp_err_t drv_st7789_get_io_handle(esp_lcd_panel_io_t **out);
esp_err_t drv_st7789_get_panel_handle(void **out);
lv_display_t *lvgl_port_add_disp(const lvgl_port_display_cfg_t *cfg);
int64_t esp_timer_get_time(void);
void vTaskDelay(unsigned ms);
void host_log(const char *fmt, ...);
void *heap_caps_malloc(size_t size, unsigned caps);
typedef int StaticSemaphore_t;
typedef int *SemaphoreHandle_t;
typedef void *TaskHandle_t;
extern unsigned stack_bytes;
#define pdPASS 1
#define portMAX_DELAY -1
#define uxTaskGetStackHighWaterMark(t) stack_bytes
#define uxTaskPriorityGet(t) 1
#define xPortGetCoreID() 0
#define xSemaphoreCreateBinaryStatic(p) (*(p)=0,p)
#define xSemaphoreGive(p) (++*(p))
#define vTaskSuspend(p) ((void)0)
int xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *name, unsigned bytes, void *arg,
                                   int pri, TaskHandle_t *task, int core, unsigned caps);
void xSemaphoreTake(SemaphoreHandle_t s, int ticks);
void vTaskDeleteWithCaps(TaskHandle_t task);
void vSemaphoreDelete(SemaphoreHandle_t s);
#define heap_caps_get_free_size(caps) 100000u
#define ESP_LOGI(tag, ...) host_log(__VA_ARGS__)
#define ESP_LOGE ESP_LOGI
#define ESP_LOGW ESP_LOGI
#define esp_err_to_name(e) "host"
#define pdMS_TO_TICKS(t) (t)
#define DMA_ATTR
#define ESP_LVGL_PORT_INIT_CONFIG() {0}
#define ESP_ERROR_CHECK(e) do { if ((e) != ESP_OK) abort(); } while (0)
#define ESP_RETURN_ON_ERROR(e,...) do { esp_err_t ec_=(e); if(ec_) return ec_; } while(0)
#define esp_lcd_panel_io_tx_param(io,c,p,n) ((io)->tx_param(io,c,p,n))
#define esp_lcd_panel_io_tx_color(io,c,p,n) ((io)->tx_color(io,c,p,n))
#define esp_lcd_panel_draw_bitmap(...) ESP_OK
#define esp_lcd_panel_io_register_event_callbacks(...) ESP_OK
#define lvgl_port_init(...) ESP_OK
#define drv_ledc_set_brightness(...) ESP_OK
#define svc_power_wake() ESP_OK
#define lvgl_port_lock(t) ((void)(t))
#define lvgl_port_unlock() ((void)0)
