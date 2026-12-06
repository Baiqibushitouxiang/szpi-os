/* On-device integration check. Only linked in the test image. */
#include "fw_common.h"
#include "fw_icons.h"
#include "svc_common.h"
#include "esp_camera.h"
#include "esp_lvgl_port.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#ifdef SZPI_CAMERA_CAPTURE_CHECK
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#endif
#ifndef SZPI_CAMERA_CAPTURE_CHECK
#include "../main/drivers/src/camera_probe.h"
#endif
#include "image_index.h"
#include "periph_lcd.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "check.foreground";
#ifdef SZPI_CAMERA_CAPTURE_CHECK
extern void szpi_camera_bench_block64(bool enable);
#define PREVIEW_SERIES "capture_ab display"
#else
extern void app_camera_bench_legacy(bool on);
#define PREVIEW_SERIES "preview_ab"
#endif
enum { WIDTH = 320, HEIGHT = 240 - FW_STATUSBAR_H, BMP_ROW = (WIDTH * 3 + 3) & ~3 };
typedef struct {
    const char *name;
    lv_obj_t *tile, *shutter, *next, *image;
    const lv_image_dsc_t *frame;
    bool viewer_name;
    unsigned tiles;
} view_t;

static lv_obj_tree_walk_res_t inspect(lv_obj_t *obj, void *ctx)
{
    view_t *v = ctx;
    if (lv_obj_is_hidden(obj)) return LV_OBJ_TREE_WALK_SKIP_CHILDREN;
    if (lv_obj_check_type(obj, &lv_image_class)) {
        const lv_image_dsc_t *d = lv_image_get_src(obj);
        lv_obj_t *parent = lv_obj_get_parent(obj);
        if (d == &icon_ui_right2 && lv_obj_check_type(parent, &lv_button_class)) v->next = parent;
        if (d == &icon_ui_file_image && lv_obj_check_type(parent, &lv_button_class)) ++v->tiles;
        if (d && lv_image_src_get_type(d) == LV_IMAGE_SRC_VARIABLE &&
            d->header.w == WIDTH && d->header.h == HEIGHT) {
            v->frame = d;
            v->image = obj;
            v->shutter = lv_obj_get_child_by_type(obj, 0, &lv_button_class);
        }
    } else if (v->name && lv_obj_check_type(obj, &lv_label_class) &&
               strcmp(lv_label_get_text(obj), v->name) == 0) {
        lv_obj_t *parent = lv_obj_get_parent(obj);
        if (lv_obj_check_type(parent, &lv_button_class)) {
            lv_obj_t *where = lv_obj_get_child_by_type(parent, 1, &lv_label_class);
            if (where && strcmp(lv_label_get_text(where), "DCIM") == 0) v->tile = parent;
        } else {
            v->viewer_name = true;
        }
    }
    return LV_OBJ_TREE_WALK_NEXT;
}

static bool valid_surface(const lv_image_dsc_t *d, lv_color_format_t cf)
{
    return d && d->data && d->header.cf == cf && d->header.w == WIDTH && d->header.h == HEIGHT &&
           d->header.stride >= WIDTH * 2 &&
           d->data_size >= (size_t)(HEIGHT - 1) * d->header.stride + WIDTH * 2;
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)le16(p) | ((uint32_t)le16(p + 2) << 16);
}

/* Reference coordinates follow the saved image: top-down, unmirrored, native RGB565. */
static void snapshot(const lv_image_dsc_t *d, uint16_t *shot)
{
    for (unsigned y = 0; y < HEIGHT; ++y) {
        const uint8_t *row = d->data + y * d->header.stride;
        for (unsigned x = 0; x < WIDTH; ++x) {
            const uint8_t *p = row + 2 * (WIDTH - 1 - x);
            shot[y * WIDTH + x] = le16(p);
        }
    }
}

/* The camera worker invalidates the preview after each published frame. Count sampling
 * intervals with updates, so a single burst of UI events cannot stand in for progress. */
static void preview_invalidation(lv_event_t *e)
{
    const lv_area_t *area = lv_event_get_param(e);
    if (area && lv_area_get_width(area) >= WIDTH / 2 && lv_area_get_height(area) >= HEIGHT / 2 &&
        strcmp(pcTaskGetName(NULL), "app_cam_prev") == 0) {
        ++*(unsigned *)lv_event_get_user_data(e);
    }
}

static void preview_draw(lv_event_t *e)
{
    ++*(unsigned *)lv_event_get_user_data(e);
}

#ifdef SZPI_HOTPATH_CHECK
typedef struct {
    unsigned *publications, generation, completed;
    bool transfer;
    uint32_t revision;
    int64_t previous, max_gap;
} write_watch_t;

static void watch_write(lv_event_t *e)
{
    write_watch_t *w = lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_FLUSH_FINISH) {
        const lv_area_t *a = lv_event_get_param(e);
        w->transfer |= a && lv_area_get_size(a) >= WIDTH * HEIGHT / 2;
    } else if (lv_event_get_code(e) == LV_EVENT_REFR_READY) {
        if (w->transfer && w->generation != *w->publications &&
            w->revision == svc_camera_photo_revision()) {
            int64_t now = esp_timer_get_time();
            if (now-w->previous > w->max_gap) w->max_gap = now-w->previous;
            w->previous = now;
            w->generation = *w->publications;
            ++w->completed;
        }
        w->transfer = false;
    }
}
#endif

static bool inspect_preview(uint16_t *shot, bool *clicked)
{
    unsigned publications = 0, last = 0, live = 0, valid = 0;
    unsigned draws = 0, last_draw = 0, drawn = 0;
    unsigned last_live_tick = 0, last_draw_tick = 0;
    bool ok = false;
    lv_obj_t *watched = NULL;
    lvgl_port_lock(0);
    lv_display_t *disp = lv_display_get_default();
#ifdef SZPI_HOTPATH_CHECK
    write_watch_t writing = {.publications=&publications, .revision=svc_camera_photo_revision()};
#endif
    lv_display_add_event_cb(disp, preview_invalidation, LV_EVENT_INVALIDATE_AREA, &publications);
    lvgl_port_unlock();

    for (unsigned i = 0; i < 70; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
        view_t v = {0};
        bool attempted = false;
        lvgl_port_lock(0);
        lv_obj_tree_walk(lv_screen_active(), inspect, &v);
        if (fw_app_mgr_is_foreground("Camera") && svc_camera_is_open() &&
            valid_surface(v.frame, LV_COLOR_FORMAT_RGB565) && v.shutter &&
            !lv_obj_has_state(v.shutter, LV_STATE_DISABLED)) {
            ++valid;
            if (!watched) {
                watched = v.image;
                lv_obj_add_event_cb(watched, preview_draw, LV_EVENT_DRAW_MAIN, &draws);
            }
            if (last != publications) {
                ++live;
                last_live_tick = i;
            }
            if (last_draw != draws) {
                ++drawn;
                last_draw_tick = i;
            }
            ok = valid >= 24 && live >= 24 && drawn >= 12 &&
                 i - last_live_tick <= 4 && i - last_draw_tick <= 4;
            if ((valid >= 32 && ok) || i == 69) {
                snapshot(v.frame, shot);
                attempted = true;
#ifdef SZPI_HOTPATH_CHECK
                writing.previous = esp_timer_get_time();
                writing.generation = publications;
                lv_display_add_event_cb(disp, watch_write, LV_EVENT_ALL, &writing);
#endif
                *clicked = lv_obj_send_event(v.shutter, LV_EVENT_SHORT_CLICKED, NULL) == LV_RESULT_OK;
#ifdef SZPI_HOTPATH_CHECK
                lv_obj_send_event(v.shutter, LV_EVENT_SHORT_CLICKED, NULL);
#endif
            }
        } else ok = false;
        last = publications;
        last_draw = draws;
        lvgl_port_unlock();
        if (attempted) break;
    }
#ifdef SZPI_HOTPATH_CHECK
    int64_t until = esp_timer_get_time() + 8000000;
    while (*clicked && writing.revision == svc_camera_photo_revision() && esp_timer_get_time() < until)
        vTaskDelay(pdMS_TO_TICKS(10));
#endif
    lvgl_port_lock(0);
#ifdef SZPI_HOTPATH_CHECK
    lv_display_remove_event_cb_with_user_data(disp, watch_write, &writing);
    bool overlap = writing.completed && svc_camera_photo_revision() == writing.revision + 1;
    ok &= overlap;
    ESP_LOGI(TAG, "write_overlap pass=%d presented=%u max_sample_gap_us=%lld revision_delta=%lu",
             overlap, writing.completed, (long long)writing.max_gap,
             (unsigned long)(svc_camera_photo_revision()-writing.revision));
#endif
    if (watched && lv_obj_is_valid(watched))
        lv_obj_remove_event_cb_with_user_data(watched, preview_draw, &draws);
    lv_display_remove_event_cb_with_user_data(disp, preview_invalidation, &publications);
    lvgl_port_unlock();
    ESP_LOGI(TAG, "preview pass=%d valid=%u live_intervals=%u draw_intervals=%u worker_invalidations=%u",
             ok, valid, live, drawn, publications);
    return ok;
}

#ifndef SZPI_CAMERA_CAPTURE_CHECK
static bool colorbar_registers(sensor_t *s, const char *phase, const char *when)
{
    int fmt = s->get_reg(s, 0x24, 0xff);
    int sync = s->get_reg(s, 0x26, 0xff);
    int div = s->get_reg(s, 0x28, 0xff);
    int pattern = s->get_reg(s, 0x2e, 0xff);
    ESP_LOGI(TAG, "dma_ab %s %s reg24=%02x reg26=%02x reg28=%02x reg2e=%02x",
             phase, when, (unsigned)fmt, (unsigned)sync, (unsigned)div, (unsigned)pattern);
    return fmt == 0xa6 && sync == 0x03 && div == 0 && pattern == 1;
}

static bool colorbar_dma_phase(const char *phase, bool direct)
{
    /* 即使模式相同也重新初始化，让三段从相同的传感器复位流程开始。 */
    esp_err_t err = esp_camera_set_psram_mode(direct);
    sensor_t *s = esp_camera_sensor_get();
    if (err != ESP_OK || esp_camera_get_psram_mode() != direct || !s ||
        s->id.PID != GC0308_PID || s->set_colorbar(s, 1) != 0 ||
        !colorbar_registers(s, phase, "start")) {
        ESP_LOGW(TAG, "dma_ab %s setup failed direct=%d err=%s", phase, direct, esp_err_to_name(err));
        return false;
    }
    /* 时间戳是 HAL 开始采集的时刻，队列中切换前的帧和过渡帧都要归还。 */
    const int64_t settled_us = esp_timer_get_time() + 500000;
    int64_t last_us = -1;
    camera_probe_sample_t previous = {0};
    unsigned valid = 0, changed = 0, row_changes[2] = {0}, xor_bits = 0;
    while (valid < 12 && esp_timer_get_time() < settled_us + 5000000) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) break;
        int64_t us = (int64_t)fb->timestamp.tv_sec * 1000000 + fb->timestamp.tv_usec;
        camera_probe_sample_t now;
        bool good = fb->format == PIXFORMAT_RGB565 && fb->width == CAM_PROBE_W &&
                    fb->height == CAM_PROBE_H && camera_probe_sample(fb->buf, fb->len, &now);
        esp_camera_fb_return(fb);
        if (!good || us <= last_us) break;
        last_us = us;
        if (us < settled_us) continue;
        if (valid) {
            unsigned delta = 0;
            for (unsigned k = 0; k < CAM_PROBE_POINTS; ++k) delta |= now.pixels[k] ^ previous.pixels[k];
            xor_bits |= delta;
            changed += delta != 0;
            for (unsigned i = 0; i < 2; ++i) row_changes[i] += now.row_hash[i] != previous.row_hash[i];
        } else {
            ESP_LOGI(TAG, "dma_ab %s first=%04x %04x %04x %04x %04x %04x %04x %04x",
                     phase, now.pixels[0], now.pixels[1], now.pixels[2], now.pixels[3],
                     now.pixels[4], now.pixels[5], now.pixels[6], now.pixels[7]);
        }
        previous = now;
        ++valid;
    }
    bool regs_ok = colorbar_registers(s, phase, "end");
    ESP_LOGI(TAG, "dma_ab %s direct=%d valid=%u pairs=%u changed=%u xor=%04x row119/120=%u/%u regs_ok=%d",
             phase, direct, valid, valid ? valid - 1 : 0, changed, xor_bits,
             row_changes[0], row_changes[1], regs_ok);
    return valid == 12 && regs_ok;
}

static void diagnose_colorbar(void)
{
    if (svc_camera_open_exclusive(SVC_CAMERA_FMT_RGB565, SVC_CAMERA_SIZE_QVGA) != ESP_OK) {
        ESP_LOGI(TAG, "colorbar diagnostic unavailable: camera busy or unavailable");
        return;
    }
    sensor_t *s = esp_camera_sensor_get();
    const bool original_dma = esp_camera_get_psram_mode();
    bool complete = false, restored = true;
    if (s && s->id.PID == GC0308_PID && s->get_reg(s, 0x2e, 0xff) == 0) {
        complete = colorbar_dma_phase("A1", original_dma) &&
                   colorbar_dma_phase("B", !original_dma) &&
                   colorbar_dma_phase("A2", original_dma);
        if (esp_camera_get_psram_mode() != original_dma)
            restored = esp_camera_set_psram_mode(original_dma) == ESP_OK;
        /* 模式切换会销毁 sensor_t，每次重新取指针。只有还原并回读成功才报告成功。 */
        s = esp_camera_sensor_get();
        restored = restored && esp_camera_get_psram_mode() == original_dma && s &&
                   s->set_colorbar(s, 0) == 0 && s->get_reg(s, 0x2e, 0xff) == 0;
    }
    esp_err_t closed = svc_camera_close();
    ESP_LOGI(TAG, "dma_ab complete=%d restored=%d original_direct=%d close=%s",
             complete, restored, original_dma, esp_err_to_name(closed));
}

#endif

static bool keep_scanning(unsigned generation)
{
    (void)generation;
    return false;
}

static bool new_photo(const image_index_t *before, char *path, size_t cap)
{
    image_index_t after = {0};
    image_index_scan(&after, "/sdcard/DCIM", keep_scanning, 0);
    unsigned added = 0;
    for (size_t i = 0; i < after.count; ++i) {
        size_t j = 0;
        while (j < before->count && strcmp(after.items[i]->path, before->items[j]->path)) j++;
        if (j == before->count) {
            added++;
            strlcpy(path, after.items[i]->path, cap);
        }
    }
    bool ok = !after.partial && added == 1;
    image_index_free(&after);
    return ok;
}


/* All hashes use the same traversal as the BMP payload, bottom row first, and hash
 * each canonical RGB565 pixel low byte first. Equality is still checked pixel by pixel. */
static uint32_t hash_pixel(uint32_t hash, uint16_t pixel)
{
    hash = (hash ^ (pixel & 255u)) * 16777619u;
    return (hash ^ (pixel >> 8)) * 16777619u;
}

static uint32_t shot_hash(const uint16_t *shot)
{
    uint32_t hash = 2166136261u;
    for (int y = HEIGHT - 1; y >= 0; --y)
        for (unsigned x = 0; x < WIDTH; ++x)
            hash = hash_pixel(hash, shot[y * WIDTH + x]);
    return hash;
}

typedef struct {
    uint32_t hash;
    unsigned mismatches;
    unsigned x, y;
    uint16_t want, got;
} comparison_t;

static void compare_pixel(comparison_t *c, unsigned x, unsigned y, uint16_t want, uint16_t got)
{
    c->hash = hash_pixel(c->hash, got);
    if (want == got) return;
    if (!c->mismatches) {
        c->x = x;
        c->y = y;
        c->want = want;
        c->got = got;
    }
    ++c->mismatches;
}

static void report_pixels(const char *stage, const comparison_t *c)
{
    ESP_LOGI(TAG, "%s hash=%08lx mismatches=%u", stage, (unsigned long)c->hash, c->mismatches);
    if (c->mismatches)
        ESP_LOGE(TAG, "%s first=(%u,%u) expected=%04x actual=%04x",
                 stage, c->x, c->y, c->want, c->got);
}

static bool check_bmp(const char *path, const uint16_t *shot)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t header[54];
    bool header_ok = fread(header, 1, sizeof(header), f) == sizeof(header) &&
        le16(header) == 0x4d42 && le32(header + 2) == sizeof(header) + HEIGHT * BMP_ROW &&
        le32(header + 10) == sizeof(header) && le32(header + 14) == 40 &&
        le32(header + 18) == WIDTH && le32(header + 22) == HEIGHT &&
        le16(header + 26) == 1 && le16(header + 28) == 24 && le32(header + 30) == 0 &&
        le32(header + 34) == HEIGHT * BMP_ROW;
    static uint8_t row[BMP_ROW];
    comparison_t c = {.hash = 2166136261u};
    unsigned rows = 0, low_bits = 0;
    while (header_ok && rows < HEIGHT && fread(row, 1, sizeof(row), f) == sizeof(row)) {
        unsigned y = HEIGHT - 1 - rows++;
        for (unsigned x = 0; x < WIDTH; ++x) {
            const uint8_t *bgr = row + 3*x;
            uint16_t rgb = ((bgr[2] >> 3) << 11) | ((bgr[1] >> 2) << 5) | (bgr[0] >> 3);
            /* The writer expands 5/6/5 to BGR24 by zero-filling the low bits. */
            if ((bgr[0] & 7) || (bgr[1] & 3) || (bgr[2] & 7)) ++low_bits;
            compare_pixel(&c, x, y, shot[y * WIDTH + x], rgb);
        }
    }
    bool complete = rows == HEIGHT && fgetc(f) == EOF && !ferror(f);
    bool closed = fclose(f) == 0;
    ESP_LOGI(TAG, "bmp header=%d rows=%u complete=%d unexpected_low_bits=%u",
             header_ok, rows, complete, low_bits);
    report_pixels("bmp", &c);
    return header_ok && complete && closed && low_bits == 0 && !c.mismatches;
}

static comparison_t compare_gallery(const lv_image_dsc_t *frame, const uint16_t *shot)
{
    comparison_t c = {.hash = 2166136261u};
    for (int y = HEIGHT - 1; y >= 0; --y) {
        const uint8_t *row = frame->data + y * frame->header.stride;
        for (unsigned x = 0; x < WIDTH; ++x)
            compare_pixel(&c, x, y, shot[y * WIDTH + x], le16(row + 2*x));
    }
    return c;
}

static bool gallery_photo(const char *stage, const char *path, const uint16_t *shot)
{
    const char *name = strrchr(path, '/') + 1;
    bool clicked = false;
    for (unsigned poll = 0, idle = 0; poll < 750 && idle < 100; ++poll, ++idle) {
        view_t v = {.name = name};
        lvgl_port_lock(0);
        lv_obj_tree_walk(lv_screen_active(), inspect, &v);
        if (clicked && v.viewer_name && valid_surface(v.frame, LV_COLOR_FORMAT_RGB565)) {
            comparison_t c = compare_gallery(v.frame, shot);
            lvgl_port_unlock();
            report_pixels(stage, &c);
            return c.mismatches == 0;
        }
        if (!clicked && !v.frame && v.tile) {
            clicked = lv_obj_send_event(v.tile, LV_EVENT_SHORT_CLICKED, NULL) == LV_RESULT_OK;
        } else if (!clicked && !v.frame && v.next && v.tiles == 24 &&
                   !lv_obj_has_state(v.next, LV_STATE_DISABLED)) {
            lv_obj_send_event(v.next, LV_EVENT_SHORT_CLICKED, NULL);
            idle = 0;
        }
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(80));
    }
    ESP_LOGE(TAG, "%s timeout tile_clicked=%d file=%s", stage, clicked, path);
    return false;
}

static bool close_to_grid(const char *path)
{
    view_t v = {.name = strrchr(path, '/') + 1};
    lvgl_port_lock(0);
    bool closed = fw_app_mgr_is_foreground("Image") && fw_app_mgr_back() == ESP_OK &&
                  fw_app_mgr_is_foreground("Image");
    if (closed) lv_obj_tree_walk(lv_screen_active(), inspect, &v);
    lvgl_port_unlock();
    return closed && !v.frame && !v.viewer_name;
}

#ifdef SZPI_CAMERA_CAPTURE_CHECK
enum { BENCH_INTERVALS = 64, BENCH_MIN_INTERVALS = 64, BENCH_TIMEOUT_US = 20000000 };
static const char *const block_labels[] = {"16a", "64a", "64b", "16b"};
enum { SOAK_US = 90000000, SOAK_GAP_US = 100000, SOAK_CYCLES = 8, SOAK_MIN_FPS = 24 };

typedef struct {
    int64_t first, last;
    uint32_t frames, max_gap, duration;
} release_window_t;

static void release_frame(release_window_t *w, int64_t now)
{
    if (w->frames == 0) w->first = now;
    else {
        if (now - w->first > w->duration) return;
        uint32_t gap = (uint32_t)(now - w->last);
        if (gap > w->max_gap) w->max_gap = gap;
    }
    w->last = now;
    ++w->frames;
}
#else
enum { BENCH_INTERVALS = 32, BENCH_MIN_INTERVALS = 24, BENCH_TIMEOUT_US = 12000000 };
#endif

typedef struct {
    uint32_t us[BENCH_INTERVALS];
    unsigned n, requests, completed, merged, dropped, lcd_errors;
    unsigned pending, batch;
    bool drew, flushed;
    uint32_t errors_before;
    int64_t previous_us;
    TaskHandle_t worker;
    lv_area_t bounds;
#ifdef SZPI_CAM_OPEN_CHECK
    uint32_t coverage;
    int64_t first_us;
#endif
#ifdef SZPI_CAMERA_CAPTURE_CHECK
    release_window_t *window;
#endif
} preview_bench_t;

/* 同一刷新可能分成多次 DRAW / FLUSH；完成事件只结算一次。所有回调均在 LVGL 锁内。 */
static void bench_drew(lv_event_t *e)
{
    preview_bench_t *b = lv_event_get_user_data(e);
    if (b->batch) b->drew = true;
}

static void bench_refresh(lv_event_t *e)
{
    preview_bench_t *b = lv_event_get_user_data(e);
    if (b->n == BENCH_INTERVALS) return;
    const lv_area_t *area = lv_event_get_param(e);
    switch (lv_event_get_code(e)) {
    case LV_EVENT_INVALIDATE_AREA:
        if (xTaskGetCurrentTaskHandle() == b->worker && area &&
            area->x1 <= b->bounds.x1 && area->x2 >= b->bounds.x2 &&
            area->y1 <= b->bounds.y1 && area->y2 >= b->bounds.y2) {
            ++b->requests;
            ++b->pending;
        }
        break;
    case LV_EVENT_REFR_START:
        b->batch = b->pending;
        b->pending = 0;
        b->drew = b->flushed = false;
        b->errors_before = periph_lcd_get_stats().failures;
#ifdef SZPI_CAM_OPEN_CHECK
        b->coverage = 0;
#endif
        break;
    case LV_EVENT_FLUSH_FINISH:
#ifdef SZPI_CAM_OPEN_CHECK
        if (b->batch && area) {
            int x1 = area->x1 > b->bounds.x1 ? area->x1 : b->bounds.x1;
            int y1 = area->y1 > b->bounds.y1 ? area->y1 : b->bounds.y1;
            int x2 = area->x2 < b->bounds.x2 ? area->x2 : b->bounds.x2;
            int y2 = area->y2 < b->bounds.y2 ? area->y2 : b->bounds.y2;
            if (x2 >= x1 && y2 >= y1)
                b->coverage += (uint32_t)(x2 - x1 + 1) * (uint32_t)(y2 - y1 + 1);
            b->flushed = b->coverage >= (uint32_t)lv_area_get_size(&b->bounds);
        }
#else
        if (b->batch && area && area->y2 >= b->bounds.y1 && area->y1 <= b->bounds.y2 &&
            area->x2 >= b->bounds.x1 && area->x1 <= b->bounds.x2) b->flushed = true;
#endif
        break;
    case LV_EVENT_REFR_READY:
        if (!b->batch) break;
        {
            int64_t now = esp_timer_get_time();
            unsigned errors = periph_lcd_get_stats().failures - b->errors_before;
            b->lcd_errors += errors;
            if (b->drew && b->flushed && !errors) {
                b->merged += b->batch - 1;
                ++b->completed;
#ifdef SZPI_CAM_OPEN_CHECK
                if (b->completed == 1) b->first_us = now;
#endif
#ifdef SZPI_CAMERA_CAPTURE_CHECK
                if (b->window) {
                    release_frame(b->window, now);
                    b->batch = 0;
                    break;
                }
#endif
                /* 首次完成丢弃，第二次仅作起点；间隔包含其间丢掉的更新。 */
                if (b->completed >= 2) {
                    if (b->previous_us) b->us[b->n++] = (uint32_t)(now - b->previous_us);
                    b->previous_us = now;
                }
            } else {
                b->dropped += b->batch;
            }
            b->batch = 0;
        }
        break;
    default:
        break;
    }
}

static bool camera_idle_at_home(void)
{
    for (unsigned i = 0; i < 100; ++i) {
        if (!fw_app_mgr_is_foreground("Home")) return false;
        if (!xTaskGetHandle("app_cam_prev") && !svc_camera_is_open()) return true;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return false;
}

static bool select_camera_mode(bool enabled)
{
    if (!camera_idle_at_home()) return false;
#ifdef SZPI_CAMERA_CAPTURE_CHECK
    if (!esp_camera_get_psram_mode()) return false;
    szpi_camera_bench_block64(enabled);
#else
    app_camera_bench_legacy(enabled);
#endif
    return true;
}

static bool start_camera_mode(bool enabled)
{
    if (!select_camera_mode(enabled)) return false;
    return fw_app_mgr_launch("Camera") == ESP_OK && fw_app_mgr_is_foreground("Camera");
}

static int compare_us(const void *a, const void *b)
{
    uint32_t left = *(const uint32_t *)a, right = *(const uint32_t *)b;
    return (left > right) - (left < right);
}

#ifdef SZPI_CAM_OPEN_CHECK
extern void szpi_cam_open_check_mode(int mode);

static lv_obj_tree_walk_res_t find_camera_surface(lv_obj_t *obj, void *ctx)
{
    if (lv_obj_check_type(obj, &lv_image_class) && lv_obj_get_child_by_type(obj, 0, &lv_button_class)) {
        *(lv_obj_t **)ctx = obj;
        return LV_OBJ_TREE_WALK_END;
    }
    return LV_OBJ_TREE_WALK_NEXT;
}

static bool camera_open_trial(const char *label, int mode, bool fallback, uint32_t *first)
{
    if (!select_camera_mode(false)) return false;
    szpi_cam_open_check_mode(mode);
    svc_power_wake();
    preview_bench_t b = {0};
    lv_obj_t *image = NULL;
    lvgl_port_lock(0);
    lv_display_t *disp = lv_display_get_default();
    unsigned start_errors = periph_lcd_get_stats().failures;
    int64_t start = esp_timer_get_time();
    bool launched = start_camera_mode(false);
    /* 持有 LVGL 锁直到观测就绪，采集任务不会先发布首帧。 */
    if (launched) lv_obj_tree_walk(lv_screen_active(), find_camera_surface, &image);
    b.worker = xTaskGetHandle("app_cam_prev");
    bool attached = false;
    if (disp && image && b.worker) {
        lv_obj_update_layout(image);
        lv_obj_get_coords(image, &b.bounds);
        attached = lv_obj_area_is_visible(image, &b.bounds) &&
                   lv_obj_add_event_cb(image, bench_drew, LV_EVENT_DRAW_MAIN, &b) &&
                   lv_display_add_event_cb(disp, bench_refresh, LV_EVENT_ALL, &b);
    }
    while (attached && b.n < BENCH_INTERVALS && fw_app_mgr_is_foreground("Camera") &&
           esp_timer_get_time() - start < 7500000 &&
           periph_lcd_get_stats().failures == start_errors) {
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(20));
        lvgl_port_lock(0);
    }
    if (disp) lv_display_remove_event_cb_with_user_data(disp, bench_refresh, &b);
    if (image && lv_obj_is_valid(image)) lv_obj_remove_event_cb_with_user_data(image, bench_drew, &b);
    const unsigned errors = periph_lcd_get_stats().failures - start_errors;
    lvgl_port_unlock();
    bool exited = fw_app_mgr_back_to_home() == ESP_OK && camera_idle_at_home();
    uint64_t span = 0;
    for (unsigned i = 0; i < b.n; ++i) span += b.us[i];
    qsort(b.us, b.n, sizeof(*b.us), compare_us);
    uint32_t p95 = b.n ? b.us[(95*b.n + 99)/100 - 1] : 0;
    unsigned fps100 = span ? (unsigned)((100000000ULL*b.n + span/2)/span) : 0;
    uint32_t first_us = b.first_us > start ? (uint32_t)(b.first_us - start) : 0;
    if (first) *first = first_us;
    bool rate = fallback ? fps100 >= 1900 && fps100 <= 2100 : fps100 > 2400 && fps100 < 2600;
    bool ok = attached && first_us && b.n == BENCH_INTERVALS && !errors && !b.dropped && rate && exited;
    ESP_LOGI(TAG, "open_check phase=%s pass=%d first_us=%lu intervals=%u fps_x100=%u gap_p95_us=%lu"
             " max_gap_us=%lu lcd_errors=%u dropped=%u exited=%d",
             label, ok, (unsigned long)first_us, b.n, fps100, (unsigned long)p95,
             (unsigned long)(b.n ? b.us[b.n-1] : 0), errors, b.dropped, exited);
    return ok;
}

static bool benchmark_open(void)
{
    uint32_t a1 = 0, a2 = 0, b1 = 0, b2 = 0;
    bool ok = camera_open_trial("cold", 1, false, NULL) &&
              camera_open_trial("baseline1", 0, false, &a1) &&
              camera_open_trial("direct1", 1, false, &b1) &&
              camera_open_trial("direct2", 1, false, &b2) &&
              camera_open_trial("baseline2", 0, false, &a2) &&
              camera_open_trial("fallback", 2, true, NULL) &&
              camera_open_trial("relearn", 1, false, NULL) &&
              camera_open_trial("direct3", 1, false, NULL);
    szpi_cam_open_check_mode(1);
    bool gain = ok && b1 + 200000 < a1 && b2 + 200000 < a2;
    ESP_LOGI(TAG, "open_check trials=%d gain=%d", ok, gain);
    return ok && gain;
}
#endif

static void report_intervals(const char *series, const char *label, uint32_t *us, unsigned n)
{
    uint64_t sum = 0;
    for (unsigned i = 0; i < n; ++i) sum += us[i];
    if (!sum) {
        ESP_LOGW(TAG, "%s %s intervals=%u timing_unavailable", series, label, n);
        return;
    }
    qsort(us, n, sizeof(*us), compare_us);
    uint32_t median = (us[(n-1)/2] + us[n/2]) / 2;
    uint32_t p95 = us[(95*n + 99)/100 - 1];
    unsigned fps100 = (unsigned)((100000000ULL * n + sum/2) / sum);
    ESP_LOGI(TAG, "%s %s intervals=%u fps=%u.%02u median_us=%lu p95_us=%lu",
             series, label, n, fps100/100, fps100%100, (unsigned long)median, (unsigned long)p95);
}

static bool measure_preview(const char *label, bool enabled, preview_bench_t *b)
{
    bool launched = start_camera_mode(enabled);
    lv_obj_t *image = NULL;
    lv_display_t *disp = NULL;
    bool attached = false;
    int64_t deadline = esp_timer_get_time() + BENCH_TIMEOUT_US;
    while (launched && esp_timer_get_time() < deadline) {
        lvgl_port_lock(0);
        if (!fw_app_mgr_is_foreground("Camera")) {
            lvgl_port_unlock();
            break;
        }
        if (!image) {
            view_t v = {0};
            lv_obj_tree_walk(lv_screen_active(), inspect, &v);
            if (valid_surface(v.frame, LV_COLOR_FORMAT_RGB565) && v.shutter &&
                !lv_obj_has_state(v.shutter, LV_STATE_DISABLED)) {
                image = v.image;
                disp = lv_display_get_default();
                b->worker = xTaskGetHandle("app_cam_prev");
                /* 和 LVGL 的失效区域一致，取控件经过父容器裁剪后的屏幕区域。 */
                lv_obj_update_layout(image);
                lv_obj_get_coords(image, &b->bounds);
                attached = b->worker && lv_obj_area_is_visible(image, &b->bounds) &&
                           lv_obj_add_event_cb(image, bench_drew, LV_EVENT_DRAW_MAIN, b) &&
                           lv_display_add_event_cb(disp, bench_refresh, LV_EVENT_ALL, b);
            }
        }
        bool done = b->n == BENCH_INTERVALS || (image && !attached);
        lvgl_port_unlock();
        if (done) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    lvgl_port_lock(0);
    if (disp) lv_display_remove_event_cb_with_user_data(disp, bench_refresh, b);
    if (image && lv_obj_is_valid(image)) lv_obj_remove_event_cb_with_user_data(image, bench_drew, b);
    lvgl_port_unlock();
    bool left = fw_app_mgr_back_to_home() == ESP_OK && camera_idle_at_home();
    bool pass = attached && left && !b->lcd_errors && b->n >= BENCH_MIN_INTERVALS;
    ESP_LOGI(TAG, PREVIEW_SERIES " %s pass=%d attached=%d requests=%u completed=%u merged=%u dropped=%u pending=%u lcd_errors=%u exited=%d",
             label, pass, attached, b->requests, b->completed, b->merged, b->dropped,
             b->pending + b->batch, b->lcd_errors, left);
    report_intervals(PREVIEW_SERIES, label, b->us, b->n);
    return pass;
}

static bool benchmark_preview(void)
{
#ifdef SZPI_CAMERA_CAPTURE_CHECK
    const char *const *labels = block_labels;
    const char *const pooled_labels[] = {"16_pooled", "64_pooled"};
#else
    static const char *const labels[] = {"old1", "new1", "new2", "old2"};
    const char *const pooled_labels[] = {"old_pooled", "new_pooled"};
#endif
    static uint32_t pooled[2][2 * BENCH_INTERVALS];
    static preview_bench_t phase;
    unsigned counts[2] = {0}, valid = 0;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned mode = i == 1 || i == 2;
#ifdef SZPI_CAMERA_CAPTURE_CHECK
        bool enabled = mode;    /* 中间两段只改变 DMA 接收块大小。 */
#else
        bool enabled = !mode;   /* 原显示基准的外侧两段走 legacy。 */
#endif
        phase = (preview_bench_t){0};
        if (measure_preview(labels[i], enabled, &phase)) {
            memcpy(pooled[mode] + counts[mode], phase.us, phase.n * sizeof(*phase.us));
            counts[mode] += phase.n;
            ++valid;
        }
    }
    bool idle = select_camera_mode(false);
    if (valid == 4) {
        report_intervals(PREVIEW_SERIES, pooled_labels[0], pooled[0], counts[0]);
        report_intervals(PREVIEW_SERIES, pooled_labels[1], pooled[1], counts[1]);
    }
    ESP_LOGI(TAG, PREVIEW_SERIES " complete=%d valid_phases=%u/4 restored=%d", valid == 4 && idle, valid, idle);
    return valid == 4 && idle;
}

#ifdef SZPI_CAMERA_CAPTURE_CHECK
/* open_preview 与快速 App 使用同一配置并由当前任务独占。直接借还 HAL 帧以读取
 * 采集时间戳；不调用寄存器、色条、PSRAM 模式或显示接口。 */
static bool measure_capture_only(const char *label, bool block64)
{
    static uint32_t capture_us[BENCH_INTERVALS], delivery_us[BENCH_INTERVALS];
    if (!select_camera_mode(block64)) {
        ESP_LOGW(TAG, "capture_ab only %s camera not idle", label);
        return false;
    }
    esp_err_t err = svc_camera_open_preview();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "capture_ab only %s open=%s", label, esp_err_to_name(err));
        return false;
    }

    unsigned n = 0, frames = 0;
    int64_t previous_capture = 0, previous_delivery = 0;
    const int64_t start = esp_timer_get_time();
    while (n < BENCH_INTERVALS && esp_timer_get_time() - start < BENCH_TIMEOUT_US) {
        camera_fb_t *fb = esp_camera_fb_get();
        int64_t delivered = esp_timer_get_time();
        if (!fb) {
            err = ESP_ERR_TIMEOUT;
            break;
        }
        int64_t captured = (int64_t)fb->timestamp.tv_sec * 1000000 + fb->timestamp.tv_usec;
        bool valid = fb->buf && fb->format == PIXFORMAT_RGB565 && fb->width == WIDTH &&
                     fb->height == 240 && fb->len == WIDTH * 240 * 2;
        esp_camera_fb_return(fb);
        if (!valid) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        if (delivered - start >= BENCH_TIMEOUT_US) break;
        if (captured < start) continue;   /* 启动时队列中可能已有旧帧。 */
        if (frames && (captured <= previous_capture || delivered <= previous_delivery)) {
            err = ESP_ERR_INVALID_STATE;
            break;
        }
        if (++frames > 2) {
            capture_us[n] = (uint32_t)(captured - previous_capture);
            delivery_us[n++] = (uint32_t)(delivered - previous_delivery);
        }
        previous_capture = captured;
        previous_delivery = delivered;
    }
    esp_err_t closed;
    int64_t close_deadline = esp_timer_get_time() + 5000000;
    do {
        closed = svc_camera_close();
        if (closed == ESP_ERR_INVALID_STATE) vTaskDelay(1);
    } while (closed == ESP_ERR_INVALID_STATE && esp_timer_get_time() < close_deadline);
    bool ok = err == ESP_OK && closed == ESP_OK && n == BENCH_INTERVALS;
    ESP_LOGI(TAG, "capture_ab only %s pass=%d frames=%u intervals=%u err=%s close=%s",
             label, ok, frames, n, esp_err_to_name(err), esp_err_to_name(closed));
    report_intervals("capture_ab sensor", label, capture_us, n);
    report_intervals("capture_ab delivery", label, delivery_us, n);
    return ok;
}

static bool benchmark_capture_only(void)
{
    unsigned valid = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (measure_capture_only(block_labels[i], i == 1 || i == 2)) ++valid;
    }
    bool restored = select_camera_mode(false);
    ESP_LOGI(TAG, "capture_ab only complete=%d valid_phases=%u/4 restored16=%d",
             valid == 4 && restored, valid, restored);
    return valid == 4 && restored;
}

static RTC_NOINIT_ATTR volatile uint32_t release_marker;
static DRAM_ATTR volatile uint32_t release_twdt;
#define RELEASE_RUNNING 0x534f414bu
#define RELEASE_WDT     0x534f5744u

void IRAM_ATTR esp_task_wdt_isr_user_handler(void)
{
    release_twdt = 1;
    if (release_marker == RELEASE_RUNNING) release_marker = RELEASE_WDT;
}

/* 首帧发布前预览对象还没有图源，用其快门按钮定位。 */
static lv_obj_tree_walk_res_t find_preview(lv_obj_t *obj, void *ctx)
{
    if (lv_obj_check_type(obj, &lv_image_class) &&
        lv_obj_get_child_by_type(obj, 0, &lv_button_class)) {
        *(lv_obj_t **)ctx = obj;
        return LV_OBJ_TREE_WALK_END;
    }
    return LV_OBJ_TREE_WALK_NEXT;
}

static void release_draw(lv_event_t *e)
{
    preview_bench_t *b = lv_event_get_user_data(e);
    if (!b->batch) return;
    const lv_image_dsc_t *src = lv_image_get_src(lv_event_get_target_obj(e));
    if (src && lv_image_src_get_type(src) == LV_IMAGE_SRC_VARIABLE &&
        valid_surface(src, LV_COLOR_FORMAT_RGB565)) b->drew = true;
}

static bool release_session(unsigned cycle)
{
    bool selected = select_camera_mode(true);
    release_window_t window = {.duration = cycle ? 0 : SOAK_US};
    static preview_bench_t b;
    b = (preview_bench_t){.window = &window};
    lv_obj_t *image = NULL;
    lvgl_port_lock(0);
    int64_t launch_us = esp_timer_get_time();
    uint32_t lcd_before = periph_lcd_get_stats().failures;
    lv_display_t *disp = lv_display_get_default();
    if (selected && fw_app_mgr_launch("Camera") == ESP_OK && fw_app_mgr_is_foreground("Camera"))
        lv_obj_tree_walk(lv_screen_active(), find_preview, &image);
    bool attached = false;
    if (image) {
        b.worker = xTaskGetHandle("app_cam_prev");
        lv_obj_update_layout(image);
        lv_obj_get_coords(image, &b.bounds);
        attached = b.worker && lv_obj_area_is_visible(image, &b.bounds) &&
                   lv_obj_add_event_cb(image, release_draw, LV_EVENT_DRAW_MAIN, &b) &&
                   lv_display_add_event_cb(disp, bench_refresh, LV_EVENT_ALL, &b);
    }
    bool full = false;
    while (attached && fw_app_mgr_is_foreground("Camera")) {
        int64_t now = esp_timer_get_time();
        if (window.frames && now - window.first >= window.duration) {
            full = true;
            break;
        }
        if (!window.frames && now - launch_us >= 5000000) break;
        lvgl_port_unlock();
        vTaskDelay(cycle ? 1 : pdMS_TO_TICKS(50));
        lvgl_port_lock(0);
    }
    int64_t elapsed = window.frames ? esp_timer_get_time() - window.first : 0;
    if (elapsed > window.duration) elapsed = window.duration;
    if (window.frames) {
        uint32_t tail = (uint32_t)(window.first + elapsed - window.last);
        if (tail > window.max_gap) window.max_gap = tail;
    }
    if (image && lv_obj_is_valid(image)) lv_obj_remove_event_cb_with_user_data(image, release_draw, &b);
    if (disp) lv_display_remove_event_cb_with_user_data(disp, bench_refresh, &b);
    uint32_t errors = periph_lcd_get_stats().failures - lcd_before;
    bool home = fw_app_mgr_back_to_home() == ESP_OK;
    lvgl_port_unlock();
    bool exited = home && camera_idle_at_home();
    bool ok = full && exited && errors == 0 && !release_twdt;
    if (cycle) {
        ESP_LOGI(TAG, "release_soak cycle=%u first_screen_ms=%ld exited=%d lcd_errors=%lu twdt=%lu pass=%d",
                 cycle, window.frames ? (long)((window.first - launch_us)/1000) : -1L,
                 exited, (unsigned long)errors, (unsigned long)release_twdt, ok);
    } else {
        unsigned intervals = window.frames ? window.frames - 1 : 0;
        unsigned fps100 = elapsed ? (unsigned)(100000000ULL * intervals / elapsed) : 0;
        ok = ok && elapsed && 1000000ULL * intervals > SOAK_MIN_FPS * (uint64_t)elapsed &&
             window.max_gap <= SOAK_GAP_US;
        ESP_LOGI(TAG, "release_soak preview pass=%d elapsed_ms=%lu frames=%u fps=%u.%02u max_gap_us=%lu lcd_errors=%lu twdt=%lu exited=%d",
                 ok, (unsigned long)(elapsed/1000), window.frames, fps100/100, fps100%100,
                 (unsigned long)window.max_gap, (unsigned long)errors, (unsigned long)release_twdt, exited);
    }
    return ok;
}

/* 连续三组稳态中位数（基线及 8 次退出共 9 点），单次低值不判作持续下降。 */
static bool release_heap_stable(uint32_t samples[9], const char *label)
{
    for (unsigned i = 0; i < 9; i += 3) qsort(samples + i, 3, sizeof(*samples), compare_us);
    bool stable = !(samples[1] > samples[4] && samples[4] > samples[7]);
    ESP_LOGI(TAG, "release_soak heap=%s early=%lu middle=%lu late=%lu stable=%d", label,
             (unsigned long)samples[1], (unsigned long)samples[4], (unsigned long)samples[7], stable);
    return stable;
}

static bool release_soak(bool previous_wdt)
{
    uint32_t internal[SOAK_CYCLES + 1], psram[SOAK_CYCLES + 1];
    unsigned passed = 0;
    release_twdt = 0;
    release_marker = RELEASE_RUNNING;
    bool monitored = esp_task_wdt_status(NULL) != ESP_ERR_INVALID_STATE;
    ESP_LOGI(TAG, "release_soak begin block=64 seconds=90 cycles=8 wdt_monitor=%d", monitored);
    bool preview = release_session(0);
    for (unsigned i = 0; i <= SOAK_CYCLES; ++i) {
        if (i && release_session(i)) ++passed;
        vTaskDelay(pdMS_TO_TICKS(200));   /* 给空闲任务回收已退出的相机任务栈。 */
        internal[i] = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        psram[i] = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ESP_LOGI(TAG, "release_soak home_sample=%u internal=%lu psram=%lu",
                 i, (unsigned long)internal[i], (unsigned long)psram[i]);
    }
    bool int_ok = release_heap_stable(internal, "internal");
    bool ps_ok = release_heap_stable(psram, "psram");
    bool idle = camera_idle_at_home();
    bool ok = preview && passed == SOAK_CYCLES && int_ok && ps_ok && monitored &&
              !release_twdt && !previous_wdt && idle;
    ESP_LOGI(TAG, "release_soak complete=%d preview=%d cycles=%u/8 heap=%d twdt=%lu prior_wdt=%d idle=%d",
             ok, preview, passed, int_ok && ps_ok, (unsigned long)release_twdt, previous_wdt, idle);
    release_marker = 0;
    return ok;
}
#endif

void foreground_check(void)
{
#ifdef SZPI_CAM_OPEN_CHECK
    const bool open_ok = benchmark_open();
#endif
#ifdef SZPI_CAMERA_CAPTURE_CHECK
    esp_reset_reason_t reason = esp_reset_reason();
    bool interrupted = (release_marker == RELEASE_RUNNING || release_marker == RELEASE_WDT) &&
                       reason != ESP_RST_POWERON;
    bool prior_wdt = interrupted && (reason == ESP_RST_TASK_WDT || reason == ESP_RST_INT_WDT ||
                                     reason == ESP_RST_WDT || release_marker == RELEASE_WDT);
    if (interrupted)
        ESP_LOGW(TAG, "release_soak interrupted reset_reason=%d prior_wdt=%d", (int)reason, prior_wdt);
    release_marker = 0;
#endif
    image_index_t before = {0};
    image_index_scan(&before, "/sdcard/DCIM", keep_scanning, 0);
    uint32_t revision = svc_camera_photo_revision();
    uint16_t *shot = heap_caps_malloc(WIDTH * HEIGHT * sizeof(*shot), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    static char path[IMG_PATH_MAX];
    path[0] = 0;
    bool clicked = false;
#ifdef SZPI_CAMERA_CAPTURE_CHECK
    const bool shot_mode = true;       /* 唯一快门验证 64 档。 */
    ESP_LOGI(TAG, "capture_ab shutter block=64 fast=1");
#else
    const bool shot_mode = false;
#endif
    bool preview = shot && start_camera_mode(shot_mode) && inspect_preview(shot, &clicked);
    bool home = fw_app_mgr_back_to_home() == ESP_OK && fw_app_mgr_is_foreground("Home");
    bool opened = home && fw_app_mgr_launch("Image") == ESP_OK && fw_app_mgr_is_foreground("Image");
    ESP_LOGI(TAG, "shutter clicked=%d buffer=%d hash=%08lx", clicked, shot != NULL,
             clicked ? (unsigned long)shot_hash(shot) : 0ul);
    for (unsigned i = 0; clicked && i < 100 && revision == svc_camera_photo_revision(); ++i)
        vTaskDelay(pdMS_TO_TICKS(50));
    bool committed = clicked && svc_camera_photo_revision() != revision;
    bool saved = committed && !before.partial && new_photo(&before, path, sizeof(path));
    image_index_free(&before);
    ESP_LOGI(TAG, "save committed=%d indexed=%d file=%s", committed, saved, path);
    bool bmp = saved && check_bmp(path, shot);
    bool gallery = saved && opened && gallery_photo("gallery", path, shot);
    bool closed = saved && opened && close_to_grid(path);
    home = fw_app_mgr_back_to_home() == ESP_OK && fw_app_mgr_is_foreground("Home");
    opened = home && fw_app_mgr_launch("Image") == ESP_OK && fw_app_mgr_is_foreground("Image");
    bool reopen = closed && opened && gallery_photo("reopen", path, shot);
    fw_app_mgr_back_to_home();
    free(shot);
    ESP_LOGI(TAG, "saved=%d gallery=%d reopened=%d file=%s bmp=%d closed_to_grid=%d home=%d",
             saved, gallery, reopen, path, bmp, closed, home);
#ifdef SZPI_CAM_OPEN_CHECK
    const bool idle = camera_idle_at_home() && !xTaskGetHandle("app_cam_save");
    const bool pixels = preview && clicked && saved && bmp && gallery && reopen;
    ESP_LOGI(TAG, "open_check complete=%d trials=%d preview=%d shutter=%d bmp=%d gallery=%d reopen=%d idle=%d",
             open_ok && pixels && idle, open_ok, preview, clicked, bmp, gallery, reopen, idle);
    return;
#endif
    bool bench = benchmark_preview();
#ifdef SZPI_CAMERA_CAPTURE_CHECK
    bool capture_only = benchmark_capture_only();
    bool soak = release_soak(prior_wdt);
#else
    diagnose_colorbar();
#endif
    bool scripts = true;
    for (int i = 0; i < 2; i++) {
        bool started = fw_script_run("/sdcard/scripts/counter.lua") == ESP_OK;
        for (int n = 0; n < 100 && !fw_script_is_running(); n++) vTaskDelay(pdMS_TO_TICKS(20));
        scripts &= started && fw_script_is_running();
        fw_script_stop();
        for (int n = 0; n < 100 && xTaskGetHandle("script_task"); n++) vTaskDelay(pdMS_TO_TICKS(20));
        scripts &= !xTaskGetHandle("script_task");
    }
    fw_app_mgr_back_to_home();
    bool acceptance = preview && clicked && saved && bmp && gallery && reopen && scripts;
    ESP_LOGI(TAG, "acceptance pass=%d preview=%d shutter=%d saved=%d bmp=%d gallery=%d reopen=%d scripts=%d",
             acceptance, preview, clicked, saved, bmp, gallery, reopen, scripts);
#ifdef SZPI_CAMERA_CAPTURE_CHECK
    ESP_LOGI(TAG, "complete pass=%d scripts=%d capture_display=%d capture_only=%d release_soak=%d dma_free=%u",
             acceptance && bench && capture_only && soak, scripts, bench, capture_only, soak,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
#else
    ESP_LOGI(TAG, "complete pass=%d scripts=%d preview_ab=%d dma_free=%u", acceptance && bench,
             scripts, bench, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
#endif
}
