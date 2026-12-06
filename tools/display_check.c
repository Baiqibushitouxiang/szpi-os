/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#include "fw_app_mgr.h"
#include "periph_lcd.h"
#include "svc_power.h"
#include "svc_camera.h"
#include "drv_common.h"
#include "esp_lcd_panel_io_interface.h"
#include "esp_lcd_panel_commands.h"
#include "fw_statusbar.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "src/misc/lv_timer_private.h" /* 当前 LVGL 仅公开周期 setter。 */
#include "src/misc/lv_area_private.h"
#include <stdlib.h>
#include <string.h>

extern void app_home_bench_fast(bool on);
extern void app_home_bench_snap_ms(unsigned ms);
extern void szpi_display_bench_copy(bool enabled);

static const char *TAG = "check.display";
enum { REPEATS = 5, KINDS = 3, FRAME_CAP = 1536, LIMIT_US = 238000000 };
enum gesture { REVERSE, SLOW, NORMAL };
typedef struct { unsigned lcd; bool home_fast; unsigned period_ms, snap_ms; bool sdk_copy; } config_t;
static const config_t config[] = {
#ifdef SZPI_DISPLAY_FINAL
    {0, false, 33, 95, false}, {1, true, 33, 95, false}
};
static const unsigned order[] = {0,1,1,0};
enum { PATTERN_MODES = 2 };
#else
    {0, false, 33, 95, false}, {1, true, 20, 95, false}, {1, true, 20, 95, true},
    {1, true, 20, 65, true}, {2, true, 20, 65, true}
};
static const unsigned order[] = {0,1,2,3,4,4,3,2,1,0};
enum { PATTERN_MODES = 3 };
#endif

typedef struct {
    uint32_t compose[FRAME_CAP], transfer[FRAME_CAP], gaps[FRAME_CAP];
    uint32_t release[KINDS][REPEATS];
    unsigned frames, intervals, reached[KINDS], requests, duplicate, empty, flushes;
    unsigned drag_ms, idle_ms, checked_periods;
    uint64_t pixels, large_pixels;
    uint32_t max_frame, max_gap, worst_pixels;
    bool overflow;
} round_t;

typedef struct {
    lv_display_t *display;
    lv_obj_t *tv;
    lv_indev_t *input;
    lv_indev_data_t pointer;
    lv_area_t bounds;
    lv_obj_t *target;
    int32_t target_x, width;
    int64_t deadline, released, target_done, previous_done, refresh_start, flush_start;
    int64_t last_flush;
    uint32_t frame_pixels, viewport_pixels, transfer_us, threshold;
    bool measuring, in_refresh, request_pending, counting_round;
    uint64_t round_pixels;
    round_t *round;
    unsigned expected_period;
    bool period_changed;
    bool dynamic_period, saw_drag_period;
} check_t;

static void delay_ms(unsigned ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1);
}

static void read_pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    check_t *c = lv_indev_get_user_data(indev);
    data->point = c->pointer.point;
    data->state = c->pointer.state;
}

static void display_event(lv_event_t *e)
{
    check_t *c = lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (c->counting_round && code == LV_EVENT_FLUSH_FINISH) {
        const lv_area_t *a = lv_event_get_param(e);
        c->round_pixels += lv_area_get_size(a);
    }
    if (!c->measuring) return;
    round_t *r = c->round;
    switch (code) {
    case LV_EVENT_REFR_REQUEST:
        ++r->requests;
        if (c->request_pending) ++r->duplicate;
        c->request_pending = true;
        break;
    case LV_EVENT_REFR_START:
        if (!c->dynamic_period && lv_display_get_refr_timer(c->display)->period != c->expected_period)
            c->period_changed = true;
        c->in_refresh = true;
        c->request_pending = false;
        c->refresh_start = esp_timer_get_time();
        c->last_flush = 0;
        c->frame_pixels = c->viewport_pixels = c->transfer_us = 0;
        break;
    case LV_EVENT_FLUSH_START:
        if (c->in_refresh) c->flush_start = esp_timer_get_time();
        break;
    case LV_EVENT_FLUSH_FINISH:
        if (c->in_refresh) {
            const lv_area_t *a = lv_event_get_param(e);
            c->last_flush = esp_timer_get_time();
            c->transfer_us += (uint32_t)(c->last_flush - c->flush_start);
            c->frame_pixels += lv_area_get_size(a);
            lv_area_t overlap;
            if (lv_area_intersect(&overlap, a, &c->bounds))
                c->viewport_pixels += lv_area_get_size(&overlap);
            ++r->flushes;
        }
        break;
    case LV_EVENT_REFR_READY:
        if (!c->in_refresh) break;
        c->in_refresh = false;
        r->pixels += c->frame_pixels;
        if (!c->frame_pixels) ++r->empty;
        if (c->viewport_pixels < c->threshold) break;
        if (r->frames >= FRAME_CAP) { r->overflow = true; break; }
        uint32_t elapsed = (uint32_t)(c->last_flush - c->refresh_start);
        r->compose[r->frames] = elapsed - c->transfer_us;
        r->transfer[r->frames++] = c->transfer_us;
        r->large_pixels += c->frame_pixels;
        if (elapsed > r->max_frame) {
            r->max_frame = elapsed;
            r->worst_pixels = c->frame_pixels;
        }
        if (c->previous_done) {
            uint32_t gap = (uint32_t)(c->last_flush - c->previous_done);
            r->gaps[r->intervals++] = gap;
            if (gap > r->max_gap) r->max_gap = gap;
        }
        c->previous_done = c->last_flush;
        if (c->released && lv_obj_get_scroll_x(c->tv) == c->target_x)
            c->target_done = c->last_flush;
        else c->target_done = 0;
        break;
    default:
        break;
    }
}

static bool home_visible(const check_t *c)
{
    return esp_timer_get_time() < c->deadline && fw_app_mgr_is_foreground(FW_APP_HOME_NAME) &&
           lv_obj_is_valid(c->tv) && lv_obj_get_screen(c->tv) == lv_screen_active();
}

static bool at_page(check_t *c, lv_obj_t *page)
{
    return lv_tileview_get_tile_active(c->tv) == page &&
           lv_obj_get_scroll_x(c->tv) == lv_obj_get_x(page) && !lv_obj_is_scrolling(c->tv);
}

/* 进度用视口宽度的百分比。反向手势先越过半页，同一次按压内折回。 */
static int drag_percent(enum gesture kind, unsigned step)
{
    if (kind == REVERSE) return step <= 9 ? 6 * (int)step : 54 - 5 * ((int)step - 9);
    if (kind == SLOW) return 4 * (int)step;
    return 10 * (int)step;
}

static bool gesture(check_t *c, enum gesture kind)
{
    unsigned steps = kind == SLOW ? 18 : kind == REVERSE ? 18 : 7;
    unsigned pacing_ms = kind == NORMAL ? 30 : 40;
    unsigned from = kind == NORMAL ? 1 : 0;
    unsigned to = kind == SLOW ? 1 : 0;
    int32_t peak = 0, motion = 0;
    bool reversed = false;
    lvgl_port_lock(0);
    if (!home_visible(c) || !at_page(c, lv_obj_get_child(c->tv, from))) {
        lvgl_port_unlock();
        return false;
    }
    c->target = lv_obj_get_child(c->tv, to);
    c->target_x = lv_obj_get_x(c->target);
    int32_t origin = lv_obj_get_scroll_x(c->tv);
    c->released = c->target_done = c->previous_done = 0;
    c->saw_drag_period = false;
    if (lv_display_get_refr_timer(c->display)->period != c->expected_period) c->period_changed = true;
    c->in_refresh = c->request_pending = false;
    c->measuring = true;
    for (unsigned i = 0; i <= steps && home_visible(c); ++i) {
        int x = 86 - drag_percent(kind, i);
        if (from) x = 100 - x;
        c->pointer.point.x = c->bounds.x1 + x * (c->width - 1) / 100;
        c->pointer.point.y = (c->bounds.y1 + c->bounds.y2) / 2;
        c->pointer.state = LV_INDEV_STATE_PRESSED;
        lv_indev_read(c->input);
        motion = (lv_obj_get_scroll_x(c->tv) - origin) * (from ? -1 : 1);
        if (motion > peak) peak = motion;
        if (motion > c->width / 8 && lv_obj_is_scrolling(c->tv)) {
            unsigned actual = lv_display_get_refr_timer(c->display)->period;
            c->round->drag_ms = actual;
            if (actual == (c->dynamic_period ? 20u : c->expected_period)) c->saw_drag_period = true;
            else c->period_changed = true;
        }
        if (peak - motion > c->width / 5) reversed = true;
        lvgl_port_unlock();
        delay_ms(pacing_ms);
        lvgl_port_lock(0);
    }
    c->released = esp_timer_get_time();
    c->pointer.state = LV_INDEV_STATE_RELEASED;
    lv_indev_read(c->input);
    bool ok = false;
    int64_t settle_by = c->released + 1500000;
    while (home_visible(c) && esp_timer_get_time() < settle_by && !c->round->overflow) {
        if (c->target_done >= c->released && at_page(c, c->target)) {
            /* 确认吸附后的最后一次大面积刷新，包括恢复网格产生的重绘。 */
            if (esp_timer_get_time() - c->target_done >= 80000) {
                ok = peak >= c->width / 4 && (kind != REVERSE || reversed);
                break;
            }
        }
        lvgl_port_unlock();
        delay_ms(10);
        lvgl_port_lock(0);
    }
    c->measuring = false;
    unsigned idle_period = lv_display_get_refr_timer(c->display)->period;
    c->round->idle_ms = idle_period;
    if (!c->saw_drag_period || idle_period != c->expected_period) c->period_changed = true;
    if (!c->period_changed) ++c->round->checked_periods;
    if (c->period_changed) ESP_LOGE(TAG, "period failed drag_seen=%d idle_ms=%u expected_idle_ms=%u",
                                    c->saw_drag_period, idle_period, c->expected_period);
    ok = ok && !c->period_changed;
    if (ok) {
        unsigned index = c->round->reached[kind]++;
        c->round->release[kind][index] = (uint32_t)(c->target_done - c->released);
    } else {
        ESP_LOGE(TAG, "gesture=%u from=%u target=%u peak=%d end=%d reverse=%d target_flush=%d",
                 kind, from, to, (int)peak, (int)motion, reversed, c->target_done != 0);
    }
    lvgl_port_unlock();
    return ok;
}

static int cmp_time(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static unsigned long p95(uint32_t *values, unsigned count)
{
    if (!count) return 0;
    qsort(values, count, sizeof(*values), cmp_time);
    return values[(95 * count + 99)/100 - 1];
}

static bool wake_check(check_t *c)
{
    if (svc_power_sleep() != ESP_OK || !svc_power_is_sleeping()) return false;
    delay_ms(80);
    for (unsigned i = 0; i < 2; ++i)
        if (svc_power_wake() != ESP_OK || svc_power_is_sleeping()) return false;
    lvgl_port_lock(0);
    bool ok = home_visible(c) && at_page(c, lv_obj_get_child(c->tv, 0));
    lvgl_port_unlock();
    return ok;
}

static void report(unsigned phase, unsigned layer, const config_t *cfg, unsigned period,
                   round_t *r, bool wake, uint32_t errors, bool ok)
{
    uint32_t releases[KINDS * REPEATS];
    unsigned n = 0;
    for (unsigned k = 0; k < KINDS; ++k) {
        memcpy(releases + n, r->release[k], r->reached[k] * sizeof(*releases));
        n += r->reached[k];
    }
    ESP_LOGI(TAG, "round=%u layer=%u lcd=%u home=%u period_ms=%u snap_ms=%u sdk_copy=%u pass=%d targets=%u/%u wake=%d lcd_errors=%lu",
             phase, layer, cfg->lcd, cfg->home_fast, period, cfg->snap_ms, cfg->sdk_copy, ok, n, KINDS*REPEATS, wake, (unsigned long)errors);
    ESP_LOGI(TAG, "round=%u observed_drag_ms=%u observed_idle_ms=%u periods_ok=%u/%u",
             phase, r->drag_ms, r->idle_ms, r->checked_periods, KINDS*REPEATS);
    ESP_LOGI(TAG, "round=%u large=%u flushes=%u gesture_pixels=%llu large_pixels=%llu slowest_frame_us=%lu slowest_pixels=%lu max_gap_us=%lu",
             phase, r->frames, r->flushes, (unsigned long long)r->pixels, (unsigned long long)r->large_pixels,
             (unsigned long)r->max_frame, (unsigned long)r->worst_pixels, (unsigned long)r->max_gap);
    ESP_LOGI(TAG, "round=%u gap_n=%u gap_p95_us=%lu compose_p95_us=%lu transfer_p95_us=%lu release_n=%u release_p95_us=%lu reverse_p95_us=%lu slow_p95_us=%lu normal_p95_us=%lu",
             phase, r->intervals, p95(r->gaps, r->intervals), p95(r->compose, r->frames),
             p95(r->transfer, r->frames), n, p95(releases, n), p95(r->release[REVERSE], r->reached[REVERSE]),
             p95(r->release[SLOW], r->reached[SLOW]), p95(r->release[NORMAL], r->reached[NORMAL]));
    ESP_LOGI(TAG, "round=%u requests=%u duplicate_requests=%u empty_refresh=%u idle_internal=%u dma_largest=%u idle_psram=%u",
             phase, r->requests, r->duplicate, r->empty,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

typedef struct {
    lv_area_t rect;
    unsigned width, height, sent, window_end, phase, variant, color;
    bool bad;
    esp_err_t (*param)(esp_lcd_panel_io_t *, int, const void *, size_t);
    esp_err_t (*pixels)(esp_lcd_panel_io_t *, int, const void *, size_t);
} wire_check_t;

static wire_check_t wire;

static uint16_t pattern_word(unsigned x, unsigned y)
{
    static const uint16_t colors[] = {0xf800, 0x07e0, 0x001f, 0x29b5};
    if (!wire.variant) return colors[wire.color % 4];
    if (x == 0 || x + 1 == wire.width || y == 0 || y + 1 == wire.height)
        return (uint16_t)(0x8135u + 71*x + 373*y);
    return ((x/3 + y/5) & 1) ? 0xda43 : 0x259c;
}

/* 持有 LVGL 锁，只在这次同步 flush 内观察实际送往面板 IO 的窗口和载荷。 */
static esp_err_t pattern_param(esp_lcd_panel_io_t *io, int cmd, const void *data, size_t n)
{
    if (cmd == LCD_CMD_CASET || cmd == LCD_CMD_RASET) {
        if (n != 4 || !data) wire.bad = true;
        else {
            const uint8_t *p = data;
            int lo = p[0]*256 + p[1], hi = p[2]*256 + p[3];
            if (cmd == LCD_CMD_CASET) {
                if (wire.phase || lo != wire.rect.x1 || hi != wire.rect.x2) wire.bad = true;
                wire.phase = 1;
            } else {
                if (wire.phase != 1 || wire.sent % wire.width ||
                    lo != wire.rect.y1 + (int)(wire.sent / wire.width) ||
                    hi < lo || hi > wire.rect.y2) wire.bad = true;
                else wire.window_end = (unsigned)(hi + 1 - wire.rect.y1) * wire.width;
                wire.phase = 2;
            }
        }
    } else if (cmd == LCD_CMD_RAMWR) {
        if (wire.phase != 2 || n) wire.bad = true;
        wire.phase = 3;
    } else if (cmd != -1) wire.bad = true;
    return wire.param(io, cmd, data, n);
}

static esp_err_t pattern_pixels(esp_lcd_panel_io_t *io, int cmd, const void *data, size_t n)
{
    /* 旧驱动把 RAMWR 和第一块颜色一起发；单窗口路径先发 RAMWR，再发若干颜色块。 */
    if (cmd == LCD_CMD_RAMWR && wire.phase == 2) wire.phase = 3;
    else if (cmd != -1) wire.bad = true;
    if (wire.phase != 3 || !data || !n || (n & 1) ||
        wire.sent > wire.window_end || n/2 > wire.window_end - wire.sent) wire.bad = true;
    if (!wire.bad) {
        const uint8_t *p = data;
        for (size_t i = 0; i < n; i += 2, ++wire.sent) {
            uint16_t expected = pattern_word(wire.sent % wire.width, wire.sent / wire.width);
            /* 本板 ST7789 配置 LCD_RGB_DATA_ENDIAN_LITTLE。 */
            if (p[i] != (uint8_t)expected || p[i+1] != (expected >> 8)) {
                wire.bad = true;
                break;
            }
        }
        if (wire.sent == wire.window_end) wire.phase = 0;
    }
    return wire.pixels(io, cmd, data, n);
}

static bool pattern_check(check_t *c)
{
    static const struct { uint8_t w, h, offset; } shapes[] = {
        {1, 1, 2}, {17, 9, 6}, {32, 17, 32}, {127, 65, 0}, {128, 65, 0}, {128, 65, 2}
    };
    enum { SHAPES = sizeof(shapes)/sizeof(shapes[0]), MAX_PIXELS = 128*65 };
    uint8_t *base = heap_caps_aligned_alloc(64, 2*MAX_PIXELS + 128, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint16_t *src = heap_caps_malloc(2 * MAX_PIXELS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_lcd_panel_io_handle_t io = NULL;
    lvgl_port_lock(0);
    lv_display_flush_cb_t flush = lv_display_get_flush_cb(c->display);
    uint32_t failures = periph_lcd_get_stats().failures;
    lvgl_port_unlock();
    bool ok = base && src && flush && drv_st7789_get_io_handle(&io) == ESP_OK &&
              io && io->tx_param && io->tx_color;
    int64_t start = esp_timer_get_time();
    unsigned samples = 0;
    uint64_t verified = 0;
    uint32_t direct = 0, fallback = 0;
    while (ok && (samples < PATTERN_MODES*2*SHAPES || esp_timer_get_time() - start < 13500000)) {
        unsigned shape = samples % SHAPES, mode = (samples / (2*SHAPES)) % PATTERN_MODES;
        wire.width = shapes[shape].w;
        wire.height = shapes[shape].h;
        wire.variant = (samples / SHAPES) % 2;
        wire.color = shape + samples/(6*SHAPES);
        unsigned count = wire.width * wire.height;
        for (unsigned i = 0; i < count; ++i) src[i] = pattern_word(i%wire.width, i/wire.width);
        uint8_t *dst = base + 64 + shapes[shape].offset;
        dst[-1] = 0x57;
        dst[2*count] = 0xab;
        lvgl_port_lock(0);
        ok = home_visible(c) && periph_lcd_set_bench_mode(mode) == ESP_OK;
        if (ok) {
#ifdef SZPI_DISPLAY_FINAL
            szpi_display_bench_copy(false);
#else
            szpi_display_bench_copy(mode != 0);
#endif
            lv_memcpy(dst, src, 2*count);
            int right = lv_display_get_horizontal_resolution(c->display) - 1;
            int bottom = lv_display_get_vertical_resolution(c->display) - 1;
            wire.rect.x1 = (shape & 1) ? right + 1 - (int)wire.width : 0;
            wire.rect.y1 = (shape & 2) ? bottom + 1 - (int)wire.height : FW_STATUSBAR_H;
            wire.rect.x2 = wire.rect.x1 + (int)wire.width - 1;
            wire.rect.y2 = wire.rect.y1 + (int)wire.height - 1;
            wire.sent = wire.window_end = wire.phase = 0;
            wire.bad = false;
            wire.param = io->tx_param;
            wire.pixels = io->tx_color;
            periph_lcd_stats_t before = periph_lcd_get_stats();
            io->tx_param = pattern_param;
            io->tx_color = pattern_pixels;
            flush(c->display, &wire.rect, dst);
            io->tx_param = wire.param;
            io->tx_color = wire.pixels;
            periph_lcd_stats_t after = periph_lcd_get_stats();
            direct += after.direct_hits - before.direct_hits;
            fallback += after.direct_fallbacks - before.direct_fallbacks;
            ok = !wire.bad && !wire.phase && wire.sent == count && dst[-1] == 0x57 &&
                 dst[2*count] == 0xab && after.failures == failures;
        }
        lvgl_port_unlock();
        if (!ok) ESP_LOGE(TAG, "pattern failed lcd=%u shape=%u checker=%u sent=%u/%u phase=%u",
                          mode, shape, wire.variant, wire.sent, count, wire.phase);
        else {
            verified += 2*count;
            ++samples;
            delay_ms(80);
        }
    }
    lvgl_port_lock(0);
    lv_obj_invalidate(lv_screen_active());
    lvgl_port_unlock();
    free(src);
    free(base);
    ESP_LOGI(TAG, "pattern pass=%d samples=%u verified_bytes=%llu direct_hits=%lu direct_fallbacks=%lu elapsed_ms=%lu",
             ok, samples, (unsigned long long)verified, (unsigned long)direct, (unsigned long)fallback,
             (unsigned long)((esp_timer_get_time() - start)/1000));
    return ok;
}

typedef struct { bool camera, ready; lv_obj_t *image; } shared_view_t;

static lv_obj_tree_walk_res_t ready_object(lv_obj_t *obj, void *ctx)
{
    if (lv_obj_is_hidden(obj)) return LV_OBJ_TREE_WALK_SKIP_CHILDREN;
    shared_view_t *view = ctx;
    if (view->camera && lv_obj_check_type(obj, &lv_image_class)) {
        const lv_image_dsc_t *d = lv_image_get_src(obj);
        lv_obj_t *shutter = lv_obj_get_child_by_type(obj, 0, &lv_button_class);
        view->ready = shutter && !lv_obj_has_state(shutter, LV_STATE_DISABLED) && d &&
                 lv_image_src_get_type(d) == LV_IMAGE_SRC_VARIABLE &&
                 d->header.cf == LV_COLOR_FORMAT_RGB565 && d->header.w == 320 &&
                 d->header.h == 240 - FW_STATUSBAR_H && d->header.stride >= 640 &&
                 d->data_size >= d->header.stride * (d->header.h - 1u) + 640 && d->data && svc_camera_is_open();
        if (view->ready) view->image = obj;
    } else if (!view->camera && lv_obj_check_type(obj, &lv_label_class)) {
        const char *s = lv_label_get_text(obj);
        view->ready = strncmp(s, "共 ", strlen("共 ")) == 0 ||
                 strcmp(s, "没有找到图片（TF 卡 / 内置存储）") == 0;
    }
    return view->ready ? LV_OBJ_TREE_WALK_END : LV_OBJ_TREE_WALK_NEXT;
}

typedef struct {
    TaskHandle_t worker;
    bool pending, rendering, drew, flushed;
    unsigned frames;
    int64_t first, last, max_gap;
} camera_watch_t;

static void camera_event(lv_event_t *e)
{
    camera_watch_t *w = lv_event_get_user_data(e);
    const lv_area_t *a = lv_event_get_param(e);
    switch (lv_event_get_code(e)) {
    case LV_EVENT_INVALIDATE_AREA:
        if (xTaskGetCurrentTaskHandle() == w->worker && a &&
            lv_area_get_width(a) >= 160 && lv_area_get_height(a) >= 100) w->pending = true;
        break;
    case LV_EVENT_REFR_START:
        w->rendering = w->pending;
        w->pending = w->drew = w->flushed = false;
        break;
    case LV_EVENT_DRAW_MAIN:
        w->drew = true;
        break;
    case LV_EVENT_FLUSH_FINISH:
        if (a && a->y2 >= FW_STATUSBAR_H) w->flushed = true;
        break;
    case LV_EVENT_REFR_READY:
        if (w->rendering && w->drew && w->flushed) {
            int64_t now = esp_timer_get_time();
            if (!w->frames) w->first = now;
            else if (now - w->last > w->max_gap) w->max_gap = now - w->last;
            w->last = now;
            ++w->frames;
        }
        w->rendering = false;
        break;
    default: break;
    }
}

static bool camera_15s(check_t *c, lv_obj_t *image)
{
    lvgl_port_lock(0);
    camera_watch_t w = {.worker = xTaskGetHandle("app_cam_prev")};
    uint32_t errors = periph_lcd_get_stats().failures;
    bool live = image && lv_obj_is_valid(image) && w.worker &&
                lv_obj_add_event_cb(image, camera_event, LV_EVENT_DRAW_MAIN, &w) &&
                lv_display_add_event_cb(c->display, camera_event, LV_EVENT_ALL, &w);
    int64_t start = esp_timer_get_time();
    while (live && w.last - w.first < 15000000) {
        int64_t now = esp_timer_get_time();
        live = fw_app_mgr_is_foreground("Camera") && svc_camera_is_open() &&
               periph_lcd_get_stats().failures == errors && now < c->deadline &&
               now - (w.frames ? w.last : start) < 2000000 && w.max_gap < 2000000;
        if (!live) break;
        lvgl_port_unlock();
        delay_ms(50);
        lvgl_port_lock(0);
    }
    lv_display_remove_event_cb_with_user_data(c->display, camera_event, &w);
    if (image && lv_obj_is_valid(image)) lv_obj_remove_event_cb_with_user_data(image, camera_event, &w);
    errors = periph_lcd_get_stats().failures - errors;
    lvgl_port_unlock();
    bool ok = live && !errors && w.max_gap < 2000000 && w.last - w.first >= 15000000;
    ESP_LOGI(TAG, "camera lcd=1 frames=%u span_ms=%lu max_gap_ms=%lu spi_errors=%lu pass=%d",
             w.frames, (unsigned long)((w.last-w.first)/1000), (unsigned long)(w.max_gap/1000),
             (unsigned long)errors, ok);
    return ok;
}

static bool shared_app(check_t *c, const char *name, const char *worker)
{
    shared_view_t view = {.camera = strcmp(name, "Camera") == 0};
    lvgl_port_lock(0);
    bool opened = (!view.camera || periph_lcd_set_bench_mode(1) == ESP_OK) &&
                  fw_app_mgr_launch(name) == ESP_OK;
    lvgl_port_unlock();
    uint64_t pixels = 0;
    int64_t until = esp_timer_get_time() + 8000000;
    while (opened && !view.ready && esp_timer_get_time() < until && esp_timer_get_time() < c->deadline) {
        lvgl_port_lock(0);
        opened = fw_app_mgr_is_foreground(name);
        if (opened) lv_obj_tree_walk(lv_screen_active(), ready_object, &view);
        if (view.ready) {
            c->round_pixels = 0;
            c->counting_round = true;
            lv_obj_invalidate(lv_screen_active());
            lv_refr_now(c->display);
            c->counting_round = false;
            pixels = c->round_pixels;
        }
        lvgl_port_unlock();
        if (!view.ready) delay_ms(40);
    }
    bool held = !view.camera || (view.ready && pixels && camera_15s(c, view.image));
    bool home = fw_app_mgr_back_to_home() == ESP_OK;
    until = esp_timer_get_time() + 5000000;
    while ((xTaskGetHandle(worker) || svc_camera_is_open()) && esp_timer_get_time() < until)
        delay_ms(20);
    bool ok = held && view.ready && pixels && home && fw_app_mgr_is_foreground(FW_APP_HOME_NAME) &&
              !xTaskGetHandle(worker) && !svc_camera_is_open();
    ESP_LOGI(TAG, "shared app=%s ready=%d pixels=%llu pass=%d idle_internal=%u idle_psram=%u",
             name, view.ready, (unsigned long long)pixels, ok,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return ok;
}

void display_check(void)
{
    check_t c = {0};
    c.deadline = esp_timer_get_time() + LIMIT_US;
    c.round = heap_caps_calloc(1, sizeof(*c.round), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    bool was_sleeping = svc_power_is_sleeping();
    bool ok = c.round && svc_power_wake() == ESP_OK && fw_app_mgr_back_to_home() == ESP_OK;
    unsigned passed = 0;
    lvgl_port_lock(0);
    c.display = lv_display_get_default();
    lv_timer_t *timer = c.display ? lv_display_get_refr_timer(c.display) : NULL;
    /* 当前 LVGL 没有周期 getter，记录实际值，包含运行时改动。 */
    uint32_t original_ms = timer ? timer->period : 0;
    c.tv = ok ? lv_obj_get_child_by_type(lv_screen_active(), 0, &lv_tileview_class) : NULL;
    lv_obj_t *original_page = NULL;
    if (c.tv && timer && lv_obj_get_child_count(c.tv) >= 2) {
        original_page = lv_tileview_get_tile_active(c.tv);
        lv_obj_update_layout(c.tv);
        lv_obj_get_coords(c.tv, &c.bounds);
        c.width = lv_obj_get_content_width(c.tv);
        c.threshold = lv_area_get_size(&c.bounds) / 2;
        c.input = lv_indev_create();
    }
    ok = c.input && c.width > 0 && c.threshold > 0;
    if (ok) {
        lv_indev_set_type(c.input, LV_INDEV_TYPE_POINTER);
        lv_indev_set_display(c.input, c.display);
        lv_indev_set_mode(c.input, LV_INDEV_MODE_EVENT);
        lv_indev_set_user_data(c.input, &c);
        lv_indev_set_read_cb(c.input, read_pointer);
        ok = lv_display_add_event_cb(c.display, display_event, LV_EVENT_ALL, &c) != NULL;
    }
    lvgl_port_unlock();
    for (unsigned i = 0; ok && i < sizeof(order)/sizeof(order[0]); ++i) {
        unsigned layer = order[i];
        const config_t *cfg = &config[layer];
        unsigned period = cfg->period_ms;
        memset(c.round, 0, sizeof(*c.round));
        lvgl_port_lock(0);
        esp_err_t err = periph_lcd_set_bench_mode(cfg->lcd);
        ok = err == ESP_OK && home_visible(&c);
        periph_lcd_stats_t before = periph_lcd_get_stats();
        c.round_pixels = 0;
        c.counting_round = ok;
        c.expected_period = period;
        c.period_changed = false;
#ifdef SZPI_DISPLAY_FINAL
        c.dynamic_period = cfg->home_fast;
#endif
        if (ok) {
            app_home_bench_fast(cfg->home_fast);
            app_home_bench_snap_ms(cfg->snap_ms);
            szpi_display_bench_copy(cfg->sdk_copy);
            lv_timer_set_period(timer, period);
            lv_tileview_set_tile_by_index(c.tv, 0, 0, LV_ANIM_OFF);
        }
        lvgl_port_unlock();
        if (!ok) {
            ESP_LOGE(TAG, "round=%u setup failed lcd=%u err=%s", i+1, cfg->lcd, esp_err_to_name(err));
            break;
        }
        delay_ms(650);
        bool wake = wake_check(&c);
        ok = wake;
        for (unsigned rep = 0; ok && rep < REPEATS; ++rep) {
            svc_power_wake();
            for (enum gesture k = REVERSE; ok && k <= NORMAL; ++k) {
                ok = gesture(&c, k);
                lvgl_port_lock(0);
                ok = ok && !c.period_changed && periph_lcd_get_stats().failures == before.failures;
                lvgl_port_unlock();
            }
        }
        delay_ms(100);
        lvgl_port_lock(0);
        periph_lcd_stats_t after = periph_lcd_get_stats();
        c.counting_round = false;
        lvgl_port_unlock();
        uint32_t errors = after.failures - before.failures;
        ESP_LOGI(TAG, "round=%u lcd=%u total_pixels=%llu direct_hits=%lu direct_fallbacks=%lu", i+1, cfg->lcd,
                 (unsigned long long)c.round_pixels,
                 (unsigned long)(after.direct_hits - before.direct_hits),
                 (unsigned long)(after.direct_fallbacks - before.direct_fallbacks));
        ok = ok && !errors && c.round->intervals && !c.round->overflow;
        report(i+1, layer, cfg, period, c.round, wake, errors, ok);
        if (ok) ++passed;
    }
    bool patterns = ok && pattern_check(&c);
    bool shared = patterns;
    if (shared) {
        const unsigned lcd = 1;
        lvgl_port_lock(0);
        shared = periph_lcd_set_bench_mode(lcd) == ESP_OK && home_visible(&c);
        app_home_bench_fast(true);
        app_home_bench_snap_ms(95);
        szpi_display_bench_copy(false);
        lv_timer_set_period(timer, 33);
        uint32_t before = periph_lcd_get_stats().failures;
        lvgl_port_unlock();
        shared = shared && shared_app(&c, "Camera", "app_cam_prev") &&
                 shared_app(&c, "Image", "image_scan");
        lvgl_port_lock(0);
        uint32_t errors = periph_lcd_get_stats().failures - before;
        lvgl_port_unlock();
        shared = shared && !errors;
        ESP_LOGI(TAG, "shared lcd=%u pass=%d lcd_errors=%lu", lcd, shared, (unsigned long)errors);
    }
    lvgl_port_lock(0);
    if (c.display) lv_display_remove_event_cb_with_user_data(c.display, display_event, &c);
    if (c.input) lv_indev_delete(c.input);
    bool restored = fw_app_mgr_is_foreground(FW_APP_HOME_NAME) || fw_app_mgr_back_to_home() == ESP_OK;
    app_home_bench_fast(true);
    app_home_bench_snap_ms(95);
    szpi_display_bench_copy(false);
    if (timer) lv_timer_set_period(timer, original_ms);
    restored &= periph_lcd_set_bench_mode(0) == ESP_OK;
    if (original_page && lv_obj_is_valid(original_page) && lv_obj_is_valid(c.tv))
        lv_tileview_set_tile(c.tv, original_page, LV_ANIM_OFF);
    lvgl_port_unlock();
    if (was_sleeping) restored &= svc_power_sleep() == ESP_OK;
    else restored &= svc_power_wake() == ESP_OK;
    free(c.round);
    ESP_LOGI(TAG, "complete pass=%d phases=%u/%u pattern=%d shared=%d restored=%d elapsed_ms=%lu",
             ok && patterns && shared && restored, passed, (unsigned)(sizeof(order)/sizeof(order[0])),
             patterns, shared, restored,
             (unsigned long)((esp_timer_get_time() - (c.deadline - LIMIT_US))/1000));
}
