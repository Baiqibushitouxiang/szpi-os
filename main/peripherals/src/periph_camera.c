/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Peripherals - 摄像头封装（按需初始化）
 *
 * esp32-camera 的 camera_fb_t 只在层内流转：对外是 periph_camera_frame_t，
 * 归还时用捕获时记下的 fb 指针（同一时刻只允许一帧在外）。
 */

#include "periph_common.h"
#include "drv_common.h"
#include "esp_log.h"
#include "esp_camera.h"
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
#include "periph_lcd.h"
#endif

static const char *TAG = "periph.camera";

static bool s_initialized = false;
static camera_fb_t *s_fb = NULL;
static framesize_t s_size;
static pixformat_t s_format;
static bool s_preview;

static framesize_t res_to_framesize(periph_camera_res_t res)
{
    switch (res) {
    case PERIPH_CAMERA_RES_VGA:  return FRAMESIZE_VGA;
    case PERIPH_CAMERA_RES_UXGA: return FRAMESIZE_UXGA;
    case PERIPH_CAMERA_RES_QVGA:
    default:                     return FRAMESIZE_QVGA;
    }
}

static esp_err_t init_camera(periph_camera_fmt_t fmt, periph_camera_res_t res, bool preview)
{
    framesize_t size = res_to_framesize(res);
    pixformat_t format = fmt == PERIPH_CAMERA_FMT_JPEG ? PIXFORMAT_JPEG : PIXFORMAT_RGB565;
    if (s_initialized) {
        return size == s_size && format == s_format && preview == s_preview
                   ? ESP_OK : ESP_ERR_INVALID_STATE;
    }

#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
    esp_err_t gate = periph_lcd_bench_camera_begin();
    if (gate != ESP_OK) return gate;
#endif
    esp_err_t err = preview ? drv_camera_init_preview() : drv_camera_init(format, size);
    if (err != ESP_OK) {
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
        periph_lcd_bench_camera_end();
#endif
        ESP_LOGW(TAG, "camera init failed (%s)", esp_err_to_name(err));
        return err;
    }

    s_size = size;
    s_format = format;
    s_preview = preview;
    s_fb = NULL;
    s_initialized = true;
    ESP_LOGI(TAG, "initialized (%s, res %d)",
             (fmt == PERIPH_CAMERA_FMT_JPEG) ? "JPEG" : "RGB565", (int)res);
    return ESP_OK;
}

esp_err_t periph_camera_init(periph_camera_fmt_t fmt, periph_camera_res_t res)
{
    return init_camera(fmt, res, false);
}

esp_err_t periph_camera_init_preview(void)
{
    return init_camera(PERIPH_CAMERA_FMT_RGB565, PERIPH_CAMERA_RES_QVGA, true);
}

esp_err_t periph_camera_deinit(void)
{
    if (!s_initialized) return ESP_OK;

    if (s_fb != NULL) {
        drv_camera_return_frame(s_fb);
        s_fb = NULL;
    }
    s_initialized = false;
    esp_err_t err = drv_camera_deinit();
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
    if (err == ESP_OK) periph_lcd_bench_camera_end();
#endif
    if (err == ESP_OK) ESP_LOGI(TAG, "deinitialized");
    return err;
}

esp_err_t periph_camera_capture(periph_camera_frame_t *frame)
{
    if (frame == NULL) return ESP_ERR_INVALID_ARG;
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    if (s_fb != NULL) return ESP_ERR_INVALID_STATE;   /* 上一帧还没归还 */

    camera_fb_t *fb = NULL;
    esp_err_t err = drv_camera_get_frame(&fb);
    if (err != ESP_OK || fb == NULL) {
        return ESP_FAIL;
    }

    if (!fb->buf || !fb->len || fb->format != s_format ||
        fb->width != resolution[s_size].width || fb->height != resolution[s_size].height ||
        (s_format == PIXFORMAT_RGB565 && fb->len != fb->width * fb->height * 2u)) {
        drv_camera_return_frame(fb);
        return ESP_ERR_INVALID_SIZE;
    }
    s_fb = fb;
    frame->width = (uint16_t)fb->width;
    frame->height = (uint16_t)fb->height;
    frame->fmt = (fb->format == PIXFORMAT_JPEG) ? PERIPH_CAMERA_FMT_JPEG
                                                : PERIPH_CAMERA_FMT_RGB565;
    frame->buf = fb->buf;
    frame->buf_len = fb->len;
    return ESP_OK;
}

esp_err_t periph_camera_release_frame(periph_camera_frame_t *frame)
{
    if (frame == NULL) return ESP_ERR_INVALID_ARG;
    if (s_fb == NULL) return ESP_ERR_INVALID_STATE;

    drv_camera_return_frame(s_fb);
    s_fb = NULL;

    frame->buf = NULL;
    frame->buf_len = 0;
    return ESP_OK;
}
