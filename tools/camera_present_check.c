/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "fw_app_mgr.h"
#include "fw_statusbar.h"
#include "periph_lcd.h"
#include "svc_camera.h"
#include "svc_power.h"
#include <stdlib.h>
#include <string.h>
#ifdef SZPI_CAM_AUDIO_CHECK
#include "camera_audio_load.h"
#endif
#ifdef SZPI_CAM_24_CHECK
#include "soc/lcd_cam_struct.h"
extern void szpi_cam_bench_24plus(bool enabled);
#endif

extern void app_camera_bench_present(bool immediate);
extern void szpi_cam_bench_fast_sensor(bool fast);
extern void szpi_lcd_bench_columns(int dir);

static const char *TAG = "check.present";
#ifdef SZPI_CAM_AUDIO_CHECK
enum { WARMUP_US = 2000000, WINDOW_US = 30000000, TIMEOUT_US = 34000000, CAPACITY = 1024 };
#elif defined(SZPI_CAM_24_CHECK)
enum { WARMUP_US = 2000000, WINDOW_US = 12000000, TIMEOUT_US = 22000000, CAPACITY = 1024 };
#else
enum { WINDOW_US = 8000000, TIMEOUT_US = 14000000, CAPACITY = 1024 };
#endif
enum { NORMAL = 0, LR = 1, RL = -1 };

typedef struct {
    const char *label;
    bool immediate, fast;
    int dir;
    unsigned minimum;
#ifdef SZPI_CAM_24_CHECK
    bool candidate;
#endif
} phase_t;

static const phase_t phases[] = {
#ifdef SZPI_CAM_AUDIO_CHECK
    {"idle A1", true, true, NORMAL, 1, true},
    {"audio B1", true, true, NORMAL, 1, true},
    {"audio B2", true, true, NORMAL, 1, true},
    {"idle A2", true, true, NORMAL, 1, true}
#elif defined(SZPI_CAM_24_CHECK)
    {"baseline A1", true, true, NORMAL, 1, false},
    {"24plus B1",   true, true, NORMAL, 1, true},
    {"24plus B2",   true, true, NORMAL, 1, true},
    {"baseline A2", true, true, NORMAL, 1, false}
#else
    {"regular20",     false, false, NORMAL, 100},
    {"immediate20",   true,  false, NORMAL, 100},
    {"immediateFast", true,  true,  NORMAL, 100},
    {"immediateFast", true,  true,  NORMAL, 100},
    {"immediate20",   true,  false, NORMAL, 100},
    {"regular20",     false, false, NORMAL, 100},
    {"FAST normal A", true,  true,  NORMAL, 80},
    {"FAST columns LR", true, true, LR,     80},
    {"FAST columns RL", true, true, RL,     80},
    {"FAST normal B", true,  true,  NORMAL, 80}
#endif
};

typedef struct {
    uint32_t gap[CAPACITY], latency[CAPACITY];
    lv_obj_t *image;
    lv_area_t bounds;
    TaskHandle_t worker;
    const uint8_t *published_data, *batch_data;
    int64_t deadline, latest_us, batch_us, flush_us, anchor, previous;
    unsigned published, pending, batch, merged, missed, presented, n, minimum;
    uint32_t lcd_start;
    uint32_t covered;
#ifdef SZPI_CAM_24_CHECK
    int64_t warm_start;
    uint32_t xclk_hz;
#endif
    bool drawn, done, overflow, expired;
} sample_t;

static const uint8_t *image_data(lv_obj_t *obj)
{
    const lv_image_dsc_t *d = lv_image_get_src(obj);
    if (!d || lv_image_src_get_type(d) != LV_IMAGE_SRC_VARIABLE || !d->data ||
        d->header.cf != LV_COLOR_FORMAT_RGB565 || d->header.w != 320 ||
        d->header.h != 240 - FW_STATUSBAR_H || d->header.stride < 640 ||
        d->data_size < (d->header.h - 1u)*d->header.stride + 640) return NULL;
    return d->data;
}

static lv_obj_tree_walk_res_t find_image(lv_obj_t *o, void *ctx)
{
    if (lv_obj_check_type(o, &lv_image_class) && lv_obj_get_child_by_type(o, 0, &lv_button_class)) {
        *(lv_obj_t **)ctx = o;
        return LV_OBJ_TREE_WALK_END;
    }
    return LV_OBJ_TREE_WALK_NEXT;
}

static void complete_frame(sample_t *s)
{
    if (!s->drawn || s->covered < lv_area_get_size(&s->bounds) ||
        s->flush_us < s->batch_us || periph_lcd_get_stats().failures != s->lcd_start) {
        s->missed += s->batch;
        return;
    }
#ifdef SZPI_CAM_24_CHECK
    if (!s->anchor) {
        if (!s->warm_start) s->warm_start = s->flush_us;
        if (s->flush_us - s->warm_start >= WARMUP_US) {
            const lcd_cam_cam_ctrl_reg_t clk = {.val = LCD_CAM.cam_ctrl.val};
            if (clk.cam_clk_sel == 3 && clk.cam_clkm_div_num >= 2 &&
                !clk.cam_clkm_div_a && !clk.cam_clkm_div_b)
                s->xclk_hz = 160000000u / clk.cam_clkm_div_num;
            s->anchor = s->previous = s->flush_us;
            /* 此帧只作间隔起点；已经排队、尚未刷出的提交属于测量窗口。 */
            s->published = s->pending;
            s->merged = s->missed = 0;
        }
        return;
    }
#endif
    ++s->presented;
    s->merged += s->batch - 1;
#ifndef SZPI_CAM_24_CHECK
    if (s->presented == 1) return;
    if (s->presented == 2) s->anchor = s->flush_us;
    else
#endif
    {
        if (s->n == CAPACITY) { s->overflow = true; return; }
        s->gap[s->n] = (uint32_t)(s->flush_us - s->previous);
        s->latency[s->n++] = (uint32_t)(s->flush_us - s->batch_us);
    }
    s->previous = s->flush_us;
    s->done = s->n >= s->minimum && s->previous - s->anchor >= WINDOW_US;
}

/* 发布相同地址的重复失效只记一次；当前相机每次提交都会交换前后台像素缓冲。 */
static void observe(lv_event_t *e)
{
    sample_t *s = lv_event_get_user_data(e);
    if (s->done || s->overflow || s->expired) return;
    const lv_area_t *a = lv_event_get_param(e);
    switch (lv_event_get_code(e)) {
    case LV_EVENT_INVALIDATE_AREA:
        if (xTaskGetCurrentTaskHandle() == s->worker && a &&
            a->x1 <= s->bounds.x1 && a->x2 >= s->bounds.x2 &&
            a->y1 <= s->bounds.y1 && a->y2 >= s->bounds.y2) {
            int64_t now = esp_timer_get_time();
            const uint8_t *p = image_data(s->image);
            if (p && p != s->published_data && now <= s->deadline) {
                s->published_data = p;
                s->latest_us = now;
                ++s->published;
                ++s->pending;
            }
        }
        break;
    case LV_EVENT_REFR_START:
        s->batch = s->pending;
        s->pending = 0;
        s->batch_data = s->published_data;
        s->batch_us = s->latest_us;
        s->covered = 0;
        s->drawn = false;
        s->flush_us = 0;
        break;
    case LV_EVENT_DRAW_MAIN:
        if (s->batch && image_data(s->image) == s->batch_data) s->drawn = true;
        break;
    case LV_EVENT_FLUSH_FINISH:
        if (s->batch && a) {
            /* LVGL 把失效区域分块；底层横条或竖列的最后一笔同步完成才返回 flush。 */
            int x1 = a->x1 > s->bounds.x1 ? a->x1 : s->bounds.x1;
            int y1 = a->y1 > s->bounds.y1 ? a->y1 : s->bounds.y1;
            int x2 = a->x2 < s->bounds.x2 ? a->x2 : s->bounds.x2;
            int y2 = a->y2 < s->bounds.y2 ? a->y2 : s->bounds.y2;
            if (x2 >= x1 && y2 >= y1) {
                s->flush_us = esp_timer_get_time();
                s->covered += (uint32_t)(x2-x1+1) * (uint32_t)(y2-y1+1);
            }
        }
        break;
    case LV_EVENT_REFR_READY:
        if (s->batch) {
            if (s->flush_us > s->deadline) s->expired = true;
            else {
                complete_frame(s);
                s->batch = 0;
            }
        }
        break;
    default: break;
    }
}

static bool idle(void)
{
    return fw_app_mgr_is_foreground(FW_APP_HOME_NAME) && !svc_camera_is_open() &&
           !xTaskGetHandle("app_cam_prev");
}

static bool wait_idle(void)
{
    for (unsigned i = 0; i < 100; ++i) {
        if (idle()) return true;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    return idle();
}

static void set_mode(bool immediate, bool fast, int dir)
{
    app_camera_bench_present(immediate);
    szpi_cam_bench_fast_sensor(fast);
    szpi_lcd_bench_columns(dir);
}

static int compare_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void report(const sample_t *s, const phase_t *p, unsigned index, unsigned errors, bool exited, bool ok)
{
    unsigned n = s->n;
    uint32_t p95 = n ? (95*n + 99)/100 - 1 : 0;
    int64_t span = s->previous - s->anchor;
    unsigned fps100 = span > 0 ? (unsigned)((100000000ULL*n + span/2)/span) : 0;
    uint32_t median = n ? (s->latency[(n-1)/2] + s->latency[n/2])/2 : 0;
    ESP_LOGI(TAG, "phase=%u mode=%s dir=%d pass=%d n=%u span_ms=%lu fps=%u.%02u gap_p95_us=%lu max_gap_us=%lu publish_to_flush_median_us=%lu publish_to_flush_p95_us=%lu",
             index+1, p->label, p->dir, ok, n, (unsigned long)(span/1000), fps100/100, fps100%100,
             (unsigned long)(n ? s->gap[p95] : 0), (unsigned long)(n ? s->gap[n-1] : 0),
             (unsigned long)median, (unsigned long)(n ? s->latency[p95] : 0));
    ESP_LOGI(TAG, "phase=%u published=%u presented=%u merged=%u missed=%u pending=%u lcd_errors=%u overflow=%d timeout=%d exited=%d",
             index+1, s->published, s->presented, s->merged, s->missed, s->pending+s->batch,
             errors, s->overflow, s->expired, exited);
}

#ifdef SZPI_CAM_AUDIO_CHECK
typedef struct { size_t free, largest; } dma_t;

static dma_t dma_now(void)
{
    multi_heap_info_t info;
    heap_caps_get_info(&info, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    return (dma_t){info.total_free_bytes, info.largest_free_block};
}
#endif

static bool run_phase(sample_t *s, unsigned index)
{
    const phase_t *p = &phases[index];
    if (!wait_idle()) return false;
    memset(s, 0, sizeof(*s));
    s->minimum = p->minimum;
    svc_power_wake();
#ifdef SZPI_CAM_AUDIO_CHECK
    const bool audio = index == 1 || index == 2;
    dma_t before = dma_now();
    if (audio && !camera_audio_load_start()) {
        camera_audio_load_end();
        return false;
    }
    dma_t opened = dma_now(), min = {SIZE_MAX, SIZE_MAX};
    unsigned polls = 0;
    bool load_ok = true;
#endif
    lvgl_port_lock(0);
    if (!idle()) {
        lvgl_port_unlock();
#ifdef SZPI_CAM_AUDIO_CHECK
        if (audio) camera_audio_load_end();
#endif
        return false;
    }
    set_mode(p->immediate, p->fast, p->dir);
#ifdef SZPI_CAM_24_CHECK
    szpi_cam_bench_24plus(p->candidate);
#endif
    lv_display_t *display = lv_display_get_default();
    s->lcd_start = periph_lcd_get_stats().failures;
    s->deadline = esp_timer_get_time() + TIMEOUT_US;
    bool attached = fw_app_mgr_launch("Camera") == ESP_OK && fw_app_mgr_is_foreground("Camera");
    lv_obj_t *label = NULL;
    if (attached) {
        label = lv_label_create(lv_layer_top());
        if (label) {
            lv_label_set_text_static(label, p->label);
            lv_obj_set_width(label, 138);
            lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_bg_opa(label, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(label, lv_color_black(), 0);
            lv_obj_set_style_text_color(label, lv_color_white(), 0);
            lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 2);
            lv_obj_set_clickable(label, false);
        }
        lv_obj_tree_walk(lv_screen_active(), find_image, &s->image);
        s->worker = xTaskGetHandle("app_cam_prev");
        attached = s->image && s->worker && label;
    }
    if (attached) {
        lv_obj_update_layout(s->image);
        lv_obj_get_coords(s->image, &s->bounds);
        attached = lv_obj_area_is_visible(s->image, &s->bounds) &&
                   lv_obj_add_event_cb(s->image, observe, LV_EVENT_DRAW_MAIN, s) &&
                   lv_display_add_event_cb(display, observe, LV_EVENT_ALL, s);
    }
    while (attached && !s->done && !s->overflow && esp_timer_get_time() < s->deadline &&
           fw_app_mgr_is_foreground("Camera") && xTaskGetHandle("app_cam_prev") == s->worker &&
           periph_lcd_get_stats().failures == s->lcd_start) {
#ifdef SZPI_CAM_AUDIO_CHECK
        const bool measuring = s->anchor != 0;
#endif
        lvgl_port_unlock();
#ifdef SZPI_CAM_AUDIO_CHECK
        if (measuring) {
            dma_t now = dma_now();
            if (now.free < min.free) min.free = now.free;
            if (now.largest < min.largest) min.largest = now.largest;
            ++polls;
        }
        if (audio) load_ok &= camera_audio_load_active();
#endif
        vTaskDelay(pdMS_TO_TICKS(50));
        lvgl_port_lock(0);
    }
#ifdef SZPI_CAM_AUDIO_CHECK
    if (audio) load_ok &= camera_audio_load_active();
#endif
    s->expired |= !s->done && esp_timer_get_time() >= s->deadline;
    bool ok = attached && s->done && !s->overflow && fw_app_mgr_is_foreground("Camera") &&
              s->published == s->presented + s->merged + s->missed + s->pending + s->batch;
    lv_display_remove_event_cb_with_user_data(display, observe, s);
    if (s->image && lv_obj_is_valid(s->image)) lv_obj_remove_event_cb_with_user_data(s->image, observe, s);
    if (label) lv_obj_delete(label);
    bool home = fw_app_mgr_back_to_home() == ESP_OK;
    lvgl_port_unlock();
    bool exited = home && wait_idle();
    lvgl_port_lock(0);
    unsigned errors = periph_lcd_get_stats().failures - s->lcd_start;
    if (exited && idle()) {
#ifdef SZPI_CAM_24_CHECK
        szpi_cam_bench_24plus(false);
#else
        set_mode(false, false, NORMAL);
#endif
    }
    else exited = false;
    lvgl_port_unlock();
    ok = ok && !errors && exited;
#ifdef SZPI_CAM_AUDIO_CHECK
    dma_t after_camera = dma_now();
    const bool audio_finished = !audio || camera_audio_load_end();
    /* FreeRTOS idle task 延后释放工作任务的 TCB 和栈。 */
    vTaskDelay(pdMS_TO_TICKS(150));
    dma_t after = dma_now();
    ok = ok && polls && load_ok && audio_finished;
    ESP_LOGI(TAG, "dma phase=%u audio=%d active_in_window=%d audio_finished=%d samples=%u before=%u/%u audio_open=%u/%u min=%u/%u camera_closed=%u/%u all_closed=%u/%u",
             index+1, audio, audio && load_ok, audio && audio_finished, polls,
             (unsigned)before.free, (unsigned)before.largest, (unsigned)opened.free, (unsigned)opened.largest,
             (unsigned)(polls ? min.free : 0), (unsigned)(polls ? min.largest : 0),
             (unsigned)after_camera.free, (unsigned)after_camera.largest,
             (unsigned)after.free, (unsigned)after.largest);
#endif
#ifdef SZPI_CAM_24_CHECK
    ok = ok && s->xclk_hz == 160000000u/7u;
    ESP_LOGI(TAG, "cam24 phase=%u candidate=%d xclk_hz=%lu warmup_ms=%lu",
             index + 1, p->candidate, (unsigned long)s->xclk_hz,
             s->anchor ? (unsigned long)((s->anchor - s->warm_start)/1000) : 0ul);
#endif
    qsort(s->gap, s->n, sizeof(*s->gap), compare_u32);
    qsort(s->latency, s->n, sizeof(*s->latency), compare_u32);
    report(s, p, index, errors, exited, ok);
    return ok;
}

void camera_present_check(void)
{
    extern void app_camera_bench_no_shutter(bool enabled);
    lvgl_port_lock(0);
    app_camera_bench_no_shutter(true);
    lvgl_port_unlock();
    sample_t *s = heap_caps_malloc(sizeof(*s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    bool ok = s && fw_app_mgr_back_to_home() == ESP_OK;
#ifdef SZPI_CAM_AUDIO_CHECK
    ok = ok && camera_audio_load_prepare();
#endif
    unsigned passed = 0;
#ifdef SZPI_CAM_24_CHECK
    unsigned candidates = 0, above_target = 0;
#endif
    for (unsigned i = 0; ok && i < sizeof(phases)/sizeof(phases[0]); ++i) {
        ok = run_phase(s, i);
        if (ok) ++passed;
#ifdef SZPI_CAM_24_CHECK
        if (ok && phases[i].candidate) {
            ++candidates;
            int64_t span = s->previous - s->anchor;
            bool above = (int64_t)s->n * 1000000 > 24 * span;
            above_target += above;
            ESP_LOGI(TAG, "cam24 candidate=%u valid=1 above_24=%d intervals=%u span_us=%lld",
                     candidates, above, s->n, (long long)span);
        }
#endif
    }
    free(s);
#ifdef SZPI_CAM_AUDIO_CHECK
    const bool cleanup = camera_audio_load_cleanup();
    ESP_LOGI(TAG, "audio fixture cleanup=%d", cleanup);
    ok = ok && cleanup;
#endif
    lvgl_port_lock(0);
    app_camera_bench_no_shutter(false);
    lvgl_port_unlock();
#ifdef SZPI_CAM_AUDIO_CHECK
    const bool gate = ok && passed == 4 && candidates == 4 && above_target == 4 && idle();
    ESP_LOGI(TAG, "cam_audio gate=%d valid_phases=%u/4 above_24=%u/4", gate, passed, above_target);
    ok = gate;
#elif defined(SZPI_CAM_24_CHECK)
    bool gate = ok && passed == 4 && candidates == 2 && above_target == 2 && idle();
    ESP_LOGI(TAG, "cam24 gate=%d valid_phases=%u/4 valid_candidates=%u/2 above_24=%u/2",
             gate, passed, candidates, above_target);
    ok = gate;
#endif
    ESP_LOGI(TAG, "complete pass=%d phases=%u/%u idle=%d", ok, passed,
             (unsigned)(sizeof(phases)/sizeof(phases[0])), idle());
}
