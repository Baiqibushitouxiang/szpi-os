/* SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * 预览任务独占采集；快门单独复制已发布帧，交给一次性任务保存。
 * 页面重建后，旧照片仍可写完，完成提示只发给接受快门的页面。
 */
#include "app_camera.h"
#include "fw_common.h"
#include "fw_icons.h"
#include "svc_common.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "app.camera";
#ifdef SZPI_CAM_PRESENT_CHECK
static bool s_immediate;
static bool s_measure_only;
void app_camera_bench_no_shutter(bool enabled) { s_measure_only = enabled; }
void app_camera_bench_present(bool immediate) { s_immediate = immediate; }
#endif
#ifndef SZPI_CAM_PRESENT_CHECK
#define s_immediate true
#endif
#ifdef SZPI_CAM_FREEZE_CHECK
/* 状态仅在 LVGL 锁内访问，采集端持续运行以隔离显示因素。 */
static int s_freeze;
void app_camera_freeze(int state) { s_freeze = state; }
#endif

#define CAM_FULL_W       320
#define CAM_FULL_H       240
#define CAM_VIEW_H       (CAM_FULL_H - FW_STATUSBAR_H)
#define CAM_CROP_Y       ((CAM_FULL_H - CAM_VIEW_H) / 2)
#define CAM_FULL_BYTES   (CAM_FULL_W * CAM_FULL_H * 2u)
#define CAM_VIEW_BYTES   (CAM_FULL_W * CAM_VIEW_H * 2u)
#ifdef SZPI_CAMERA_BENCH
#include "esp_timer.h"
static bool s_legacy;
/* 仅用于诊断构建，在相机完全退出后切换。 */
void app_camera_bench_legacy(bool on) { s_legacy = on; }
static unsigned s_samples;
static int64_t s_capture_us, s_mirror_us, s_lock_us, s_publish_us;
#else
#define s_legacy false
#endif

/* 下列共享状态只在 LVGL 锁内访问。照片一旦移交给后台任务便与页面无关。 */
static lv_obj_t *s_img, *s_btn;
static lv_image_dsc_t s_dsc;
static uint16_t *s_front;
static TaskHandle_t s_worker;
static unsigned s_generation;
static bool s_active, s_valid, s_saving;

typedef struct {
    unsigned generation;
    int64_t captured_at;
    uint16_t pixels[];
} camera_photo_t;

static inline uint16_t swap_pixel(uint16_t p)
{
    return (uint16_t)((p >> 8) | (p << 8));
}

/* 同一变换可逆。先读出左右两点，保存时可直接在快照上还原。 */
static void mirror_swap_rows(const uint16_t *src, uint16_t *dst)
{
    _Static_assert(CAM_FULL_W % 2 == 0, "camera rows must contain pixel pairs");
    for (size_t row = 0; row < CAM_VIEW_H; ++row) {
        for (size_t x = 0; x < CAM_FULL_W / 2; ++x) {
            size_t other = CAM_FULL_W - 1 - x;
            uint16_t left = src[x], right = src[other];
            dst[x] = swap_pixel(right);
            dst[other] = swap_pixel(left);
        }
        src += CAM_FULL_W;
        dst += CAM_FULL_W;
    }
}

static void save_photo_task(void *arg)
{
    camera_photo_t *photo = arg;
    unsigned generation = photo->generation;
    mirror_swap_rows(photo->pixels, photo->pixels);
    esp_err_t err = svc_camera_save_photo(photo->captured_at, photo->pixels, CAM_FULL_W, CAM_VIEW_H);
    heap_caps_free(photo);

    lvgl_port_lock(0);
    s_saving = false;
    if (s_active && generation == s_generation)
        fw_ui_toast(err == ESP_OK ? "已保存" : "拍照失败", 2000);
    lvgl_port_unlock();
    vTaskDelete(NULL);
}

static bool current(unsigned generation)
{
    lvgl_port_lock(0);
    bool active = s_active && generation == s_generation;
    lvgl_port_unlock();
    return active;
}

static esp_err_t preview_frame(unsigned generation, uint16_t **back)
{
    svc_camera_frame_t f;
#ifdef SZPI_CAMERA_BENCH
    int64_t t0 = esp_timer_get_time();
#endif
    esp_err_t err = svc_camera_capture(&f);
    if (err != ESP_OK) return err;
#ifdef SZPI_CAMERA_BENCH
    int64_t t1 = esp_timer_get_time();
#endif
    if (f.data && !f.jpeg && f.width == CAM_FULL_W && f.height == CAM_FULL_H &&
        f.len == CAM_FULL_BYTES) {
        mirror_swap_rows((const uint16_t *)f.data + CAM_CROP_Y * CAM_FULL_W, *back);
    } else {
        err = ESP_ERR_INVALID_SIZE;
    }
    svc_camera_release();
    if (err != ESP_OK) return err;

#ifdef SZPI_CAMERA_BENCH
    int64_t t2 = esp_timer_get_time();
#endif
    lvgl_port_lock(0);
#ifdef SZPI_CAMERA_BENCH
    int64_t t3 = esp_timer_get_time();
#endif
    if (s_active && generation == s_generation) {
#ifdef SZPI_CAM_FREEZE_CHECK
        if (s_freeze && s_valid) {
            if (s_freeze == 2) lv_obj_invalidate(s_img);
            lvgl_port_unlock();
            return ESP_OK;
        }
#endif
        if (s_legacy) {
            memcpy(s_front, *back, CAM_VIEW_BYTES);
        } else {
            /* 同步刷屏结束后 LVGL 才释放锁，旧显示缓冲此时可交还给采集任务。 */
            lv_image_cache_drop(&s_dsc);
            uint16_t *old_front = s_front;
            s_front = *back;
            *back = old_front;
            s_dsc.data = (const uint8_t *)s_front;
        }
        if (!s_valid) {
            lv_image_set_src(s_img, &s_dsc);
            lv_obj_set_disabled(s_btn, false);
            s_valid = true;
        }
        lv_obj_invalidate(s_img);
        if (s_immediate && !s_legacy) {
            lv_display_t *disp = lv_obj_get_display(s_img);
            lv_timer_t *refresh = lv_display_get_refr_timer(disp);
            if (refresh) {
                lv_timer_ready(refresh);
                lvgl_port_task_wake(LVGL_PORT_EVENT_DISPLAY, disp);
            }
        }
#ifdef SZPI_CAMERA_BENCH
        ++s_samples;
        s_capture_us += t1 - t0;
        s_mirror_us += t2 - t1;
        s_lock_us += t3 - t2;
        s_publish_us += esp_timer_get_time() - t3;
#endif
    }
    lvgl_port_unlock();
    return ESP_OK;
}

static void camera_worker(void *arg)
{
    (void)arg;
    for (;;) {
        lvgl_port_lock(0);
        unsigned generation = s_generation;
        bool active = s_active;
        lvgl_port_unlock();

        esp_err_t err = ESP_OK;
        uint16_t *back = NULL;
        if (active) {
            back = heap_caps_malloc(CAM_VIEW_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!back) err = ESP_ERR_NO_MEM;
            else if (s_legacy)
                err = svc_camera_open_exclusive(SVC_CAMERA_FMT_RGB565, SVC_CAMERA_SIZE_QVGA);
            else err = svc_camera_open_preview();
        }
#ifdef SZPI_CAMERA_BENCH
        s_samples = 0;
        s_capture_us = s_mirror_us = s_lock_us = s_publish_us = 0;
#endif
        bool opened = active && err == ESP_OK;
        while (opened && err == ESP_OK && current(generation)) {
            err = preview_frame(generation, &back);
#ifdef SZPI_CAMERA_BENCH
            if (s_legacy && err == ESP_OK) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
#endif
        }
        lvgl_port_lock(0);
        s_valid = false;
        lvgl_port_unlock();
        if (opened) {
            esp_err_t closed;
            do {
                closed = svc_camera_close();
                if (closed == ESP_ERR_INVALID_STATE) vTaskDelay(1);
            } while (closed == ESP_ERR_INVALID_STATE);
            if (err == ESP_OK) err = closed;
        }
        heap_caps_free(back);
#ifdef SZPI_CAMERA_BENCH
        if (s_samples) {
            ESP_LOGI(TAG, "cadence legacy=%d frames=%u mean_us capture=%u mirror_release=%u lock_wait=%u publish=%u",
                     s_legacy, s_samples, (unsigned)(s_capture_us/s_samples),
                     (unsigned)(s_mirror_us/s_samples), (unsigned)(s_lock_us/s_samples),
                     (unsigned)(s_publish_us/s_samples));
        }
#endif

        lvgl_port_lock(0);
        if (s_active && generation != s_generation) {
            lvgl_port_unlock();
            continue;
        }
        /* 退出确认：此后该任务不再访问硬件、页面或缓冲。 */
        s_worker = NULL;
        if (s_active && err != ESP_OK) {
            lv_image_set_src(lv_obj_get_child(s_btn, 0), &icon_ui_refresh);
            lv_obj_set_disabled(s_btn, false);
            fw_ui_toast("摄像头打开或取帧失败", 2000);
            ESP_LOGW(TAG, "preview stopped: %s", esp_err_to_name(err));
        }
        lvgl_port_unlock();
        break;
    }
    vTaskDelete(NULL);
}

static void start_worker(void)
{
    lv_image_set_src(lv_obj_get_child(s_btn, 0), &icon_ui_camera);
    lv_obj_set_disabled(s_btn, true);
    if (s_worker) {
        xTaskNotifyGive(s_worker);
        return;
    }
    if (xTaskCreate(camera_worker, "app_cam_prev", 4096, NULL, 3, &s_worker) != pdPASS) {
        s_worker = NULL;
        lv_image_set_src(lv_obj_get_child(s_btn, 0), &icon_ui_refresh);
        lv_obj_set_disabled(s_btn, false);
        fw_ui_toast("内存不足", 2000);
    }
}

static void capture_cb(lv_event_t *e)
{
    (void)e;
#ifdef SZPI_CAM_PRESENT_CHECK
    if (s_measure_only) return;
#endif
    if (!s_worker) {
        start_worker();
        return;
    }
    if (!s_active || !s_valid || s_saving) return;
    camera_photo_t *photo = heap_caps_malloc(sizeof(*photo) + CAM_VIEW_BYTES,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!photo) {
        fw_ui_toast("内存不足", 2000);
        return;
    }
    photo->generation = s_generation;
    photo->captured_at = svc_time_is_synced() ? svc_time_now() : 0;
    memcpy(photo->pixels, s_front, CAM_VIEW_BYTES);
    s_saving = true;
    if (xTaskCreate(save_photo_task, "app_cam_save", 4096, photo, 2, NULL) != pdPASS) {
        s_saving = false;
        heap_caps_free(photo);
        fw_ui_toast("内存不足", 2000);
        return;
    }
    fw_ui_toast("拍照中…", 1500);
}

static void *camera_on_create(void)
{
    s_front = heap_caps_calloc(1, CAM_VIEW_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_front) {
        fw_ui_toast("内存不足", 2000);
        return NULL;
    }
    lv_obj_t *body;
    lv_obj_t *root = fw_ui_page(&body);
    lv_obj_set_style_pad_all(body, 0, 0);
    lv_obj_set_style_pad_row(body, 0, 0);
    s_img = lv_image_create(body);
    lv_obj_set_width(s_img, lv_pct(100));
    lv_obj_set_flex_grow(s_img, 1);
    s_btn = fw_ui_icon_btn(s_img, &icon_ui_camera, NULL, 52, capture_cb, NULL);
    lv_obj_align(s_btn, LV_ALIGN_BOTTOM_RIGHT, -8, -8);
    s_dsc = (lv_image_dsc_t){
        .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                   .w = CAM_FULL_W, .h = CAM_VIEW_H, .stride = CAM_FULL_W * 2},
        .data_size = CAM_VIEW_BYTES, .data = (const uint8_t *)s_front,
    };
    return root;
}

static void camera_on_pause(void *ctx)
{
    (void)ctx;
    s_active = false;
    s_valid = false;
    ++s_generation;
    if (s_worker) xTaskNotifyGive(s_worker);
}

static void camera_on_show(void *ctx)
{
    (void)ctx;
    if (s_active) return;
    s_active = true;
    ++s_generation;
    start_worker();
}

static void camera_on_destroy(void *ctx)
{
    camera_on_pause(ctx);
    lv_obj_delete(ctx);
    lv_image_cache_drop(&s_dsc);
    s_img = s_btn = NULL;
    heap_caps_free(s_front);
    s_front = NULL;
    s_dsc.data = NULL;
}

const fw_app_desc_t app_camera_desc = {
    .name = "Camera",
    .title = "相机",
    .icon = &icon_home_camera,
    .on_create = camera_on_create,
    .on_start = camera_on_show,
    .on_pause = camera_on_pause,
    .on_resume = camera_on_show,
    .on_destroy = camera_on_destroy,
};
