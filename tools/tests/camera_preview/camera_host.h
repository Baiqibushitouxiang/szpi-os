#pragma once
#include <assert.h>
#include <stdio.h>
#include "svc_camera.h"
#include "periph_camera.h"

#define ESP_LOGI(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define ESP_LOGW ESP_LOGI
#define ESP_LOGE ESP_LOGI
#define esp_err_to_name(e) "host"
#define heap_caps_get_free_size(caps) 0u
#define heap_caps_get_largest_free_block(caps) 0u

typedef enum { PIXFORMAT_RGB565, PIXFORMAT_JPEG } pixformat_t;
typedef enum { FRAMESIZE_QVGA, FRAMESIZE_VGA, FRAMESIZE_UXGA } framesize_t;
typedef struct { unsigned width, height; } resolution_t;
extern const resolution_t resolution[];
typedef struct {
    int pin_pwdn, pin_reset, pin_xclk, pin_sccb_sda, pin_sccb_scl, sccb_i2c_port;
    int pin_d0, pin_d1, pin_d2, pin_d3, pin_d4, pin_d5, pin_d6, pin_d7;
    int pin_vsync, pin_href, pin_pclk, xclk_freq_hz, ledc_timer, ledc_channel, jpeg_quality;
    pixformat_t pixel_format;
    framesize_t frame_size;
    unsigned fb_count, fb_location, grab_mode;
} camera_config_t;
typedef struct {
    uint8_t *buf;
    size_t len, width, height;
    pixformat_t format;
    struct { long tv_sec, tv_usec; } timestamp;
} camera_fb_t;
typedef struct sensor {
    struct { int PID; } id;
    struct { framesize_t framesize; } status;
    pixformat_t pixformat;
    int (*get_reg)(struct sensor *, int, int);
    int (*set_reg)(struct sensor *, int, int, int);
} sensor_t;
enum { GC0308_PID = 155, CAMERA_FB_IN_PSRAM, CAMERA_GRAB_LATEST, CAMERA_GRAB_WHEN_EMPTY,
       DRV_PCA9557_DVP_PWDN, LEDC_TIMER_1, LEDC_CHANNEL_1, SVC_EVENT_CAMERA_STATE_CHANGED,
       GPIO_NUM_16, GPIO_NUM_18, GPIO_NUM_8, GPIO_NUM_17, GPIO_NUM_15, GPIO_NUM_6, GPIO_NUM_4,
       GPIO_NUM_9, GPIO_NUM_5, GPIO_NUM_7, GPIO_NUM_3, GPIO_NUM_46 };
bool esp_camera_get_psram_mode(void);
sensor_t *esp_camera_sensor_get(void);
esp_err_t esp_camera_init(const camera_config_t *cfg);
esp_err_t esp_camera_deinit(void);
camera_fb_t *esp_camera_fb_get(void);
void esp_camera_fb_return(camera_fb_t *fb);
esp_err_t drv_pca9557_set_pin(int pin, int level);
esp_err_t drv_camera_init(pixformat_t fmt, framesize_t size);
esp_err_t drv_camera_init_preview(void);
esp_err_t drv_camera_get_frame(camera_fb_t **fb);
void drv_camera_return_frame(camera_fb_t *fb);
esp_err_t drv_camera_deinit(void);

typedef const void *TaskHandle_t;
typedef bool StaticSemaphore_t;
typedef bool *SemaphoreHandle_t;
enum { pdTRUE = 1, portMAX_DELAY = -1 };
extern TaskHandle_t current_task;
#define xTaskGetCurrentTaskHandle() current_task
#define xSemaphoreCreateMutexStatic(p) (p)
static inline bool xSemaphoreTake(SemaphoreHandle_t m, int timeout)
{
    (void)timeout;
    if (*m) return false;
    *m = true;
    return true;
}
static inline void xSemaphoreGive(SemaphoreHandle_t m) { assert(*m); *m = false; }
void svc_event_bus_publish(int type, const void *value, size_t len);
void svc_web_set_hold(bool hold);
esp_err_t svc_storage_mkdir(const char *path);
esp_err_t svc_time_format(int64_t t, const char *fmt, char *out, size_t cap);
