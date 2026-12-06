#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

void *lcd_host_copy(void *dst, const void *src, size_t bytes);
#ifdef LCD_HOST_TRACE_COPY
#define memcpy lcd_host_copy
#endif

typedef int esp_err_t;
typedef int BaseType_t;
typedef struct { unsigned count, maximum; } StaticSemaphore_t;
typedef StaticSemaphore_t *SemaphoreHandle_t;
#define pdFALSE 0
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
#define portYIELD_FROM_ISR() lcd_host_yield()
SemaphoreHandle_t xSemaphoreCreateCountingStatic(unsigned maximum, unsigned initial, StaticSemaphore_t *storage);
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t semaphore, BaseType_t *woken);
BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, unsigned ticks);
void lcd_host_yield(void);
enum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM,
       ESP_ERR_NOT_SUPPORTED, ESP_ERR_TIMEOUT, ESP_ERR_INVALID_SIZE };
typedef struct { int x1, y1, x2, y2; } lv_area_t;
typedef int lv_display_t;
typedef void (*flush_cb_t)(lv_display_t *, const lv_area_t *, uint8_t *);
#define lv_area_get_width(a) ((a)->x2 - (a)->x1 + 1)
#define lv_area_get_height(a) ((a)->y2 - (a)->y1 + 1)
#include "periph_lcd.h"

typedef void *esp_lcd_panel_handle_t;
typedef void *esp_lcd_panel_io_handle_t;
typedef uintptr_t esp_lcd_spi_bus_handle_t;
enum { DRV_LCD_H_RES = 320, DRV_LCD_V_RES = 240, GPIO_NUM_40, GPIO_NUM_41, GPIO_NUM_39,
       SPI3_HOST, GPIO_NUM_NC, SPI_DMA_CH_AUTO, LCD_RGB_ELEMENT_ORDER_RGB, LCD_RGB_DATA_ENDIAN_LITTLE,
       DRV_PCA9557_LCD_CS, LCD_CMD_CASET = 0x2a, LCD_CMD_RASET = 0x2b, LCD_CMD_RAMWR = 0x2c };
typedef struct { int sclk_io_num, mosi_io_num, miso_io_num, quadwp_io_num, quadhd_io_num, max_transfer_sz; } spi_bus_config_t;
typedef struct {
    int dc_gpio_num, cs_gpio_num, pclk_hz, lcd_cmd_bits, lcd_param_bits, spi_mode, trans_queue_depth;
    struct { bool psram_dma_direct; } flags;
} esp_lcd_panel_io_spi_config_t;
typedef struct { int reset_gpio_num, rgb_ele_order, data_endian, bits_per_pixel; } esp_lcd_panel_dev_config_t;
typedef int esp_lcd_panel_io_event_data_t;
typedef struct {
    bool (*on_color_trans_done)(void *, esp_lcd_panel_io_event_data_t *, void *);
} esp_lcd_panel_io_callbacks_t;
typedef struct { int task_stack; } lvgl_port_cfg_t;
typedef struct {
    void *io_handle, *panel_handle;
    int buffer_size, double_buffer, hres, vres, monochrome;
    struct { bool swap_xy, mirror_x, mirror_y; } rotation;
    struct { bool buff_dma, buff_spiram; } flags;
} lvgl_port_display_cfg_t;
#define ESP_LVGL_PORT_INIT_CONFIG() {0}
#define DMA_ATTR
#define IRAM_ATTR
#define ESP_LOGI(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define ESP_LOGE ESP_LOGI
#define ESP_LOGW ESP_LOGI
#define esp_err_to_name(e) "mock"
#define ESP_ERROR_CHECK(e) do { if ((e) != ESP_OK) abort(); } while (0)
#define ESP_RETURN_ON_ERROR(e, ...) do { esp_err_t result_ = (e); if (result_) return result_; } while (0)

esp_err_t drv_st7789_init(void);
esp_err_t drv_st7789_get_panel_handle(esp_lcd_panel_handle_t *out);
esp_err_t drv_st7789_get_io_handle(esp_lcd_panel_io_handle_t *out);
esp_err_t drv_st7789_begin_window(int x1, int y1, int x2, int y2);
esp_err_t esp_lcd_panel_draw_bitmap(void *p, int x1, int y1, int x2, int y2, const void *buf);
esp_err_t esp_lcd_panel_io_tx_param(void *io, int cmd, const void *data, size_t len);
esp_err_t esp_lcd_panel_io_tx_color(void *io, int cmd, const void *data, size_t len);
void lv_display_set_flush_cb(lv_display_t *d, flush_cb_t cb);
void lv_display_flush_ready(lv_display_t *d);
int64_t esp_timer_get_time(void);
bool esp_ptr_external_ram(const void *p);
bool esp_ptr_dma_ext_capable(const void *p);
size_t esp_cache_get_line_size_by_addr(const void *p);
void vTaskDelay(unsigned t);
#define spi_bus_initialize(...) ESP_OK
esp_err_t esp_lcd_new_panel_io_spi(esp_lcd_spi_bus_handle_t bus, const esp_lcd_panel_io_spi_config_t *cfg,
                                   esp_lcd_panel_io_handle_t *out);
#define esp_lcd_new_panel_st7789(io,cfg,out) ((void)(cfg), *(out)=(void *)2, ESP_OK)
#define esp_lcd_panel_init(...) ESP_OK
#define esp_lcd_panel_reset(...) ESP_OK
#define esp_lcd_panel_invert_color(...) ESP_OK
#define esp_lcd_panel_swap_xy(...) ESP_OK
#define esp_lcd_panel_mirror(...) ESP_OK
#define esp_lcd_panel_disp_on_off(...) ESP_OK
#define drv_pca9557_set_pin(...) ESP_OK
#define lvgl_port_init(...) ESP_OK
lv_display_t *lvgl_port_add_disp(const lvgl_port_display_cfg_t *cfg);
esp_err_t esp_lcd_panel_io_register_event_callbacks(void *io, const esp_lcd_panel_io_callbacks_t *cb, void *ctx);
#define lvgl_port_lock(...) ((void)0)
#define lvgl_port_unlock() ((void)0)
#define lv_obj_set_style_bg_color(...) ((void)0)
#define drv_ledc_set_brightness(...) ESP_OK

#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
#include "periph_camera.h"
typedef struct { void (*callback)(void *); const char *name; } esp_timer_create_args_t;
typedef void *esp_timer_handle_t;
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *timer);
esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t us);
esp_err_t esp_timer_stop(esp_timer_handle_t timer);
void esp_system_abort(const char *reason);
typedef enum { FRAMESIZE_QVGA, FRAMESIZE_VGA, FRAMESIZE_UXGA } framesize_t;
typedef enum { PIXFORMAT_RGB565, PIXFORMAT_JPEG } pixformat_t;
typedef struct { size_t width, height; } resolution_t;
extern const resolution_t resolution[];
typedef struct { uint8_t *buf; size_t len, width, height; pixformat_t format; } camera_fb_t;
esp_err_t drv_camera_init(pixformat_t format, framesize_t size);
esp_err_t drv_camera_init_preview(void);
esp_err_t drv_camera_deinit(void);
esp_err_t drv_camera_get_frame(camera_fb_t **out);
void drv_camera_return_frame(camera_fb_t *fb);
#endif
