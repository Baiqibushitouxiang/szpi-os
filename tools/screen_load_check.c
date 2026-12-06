/* 仅链接到平台诊断镜像。显示器与 Panel IO 的临时钩子只在一次同步刷新内有效。 */
#include "periph_lcd.h"
#include "drv_common.h"
#include "svc_power.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_io_interface.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include <stdlib.h>
#include <string.h>

extern esp_err_t szpi_lcd_screen_load_config(unsigned rows, bool bottom_first, bool full_slot);
static const char *TAG = "check.screen_load";
enum { W = 320, H = 240, N = 32 };
typedef struct {
    const char *label;
    unsigned rows;
    bool bottom, full_slot, local;
} phase_t;
typedef struct {
    lv_display_t *display;
    lv_obj_t *overlay, *label, *marker;
    lv_display_flush_cb_t flush;
    esp_lcd_panel_io_t *io;
    esp_err_t (*param)(esp_lcd_panel_io_t *, int, const void *, size_t);
    esp_err_t (*color)(esp_lcd_panel_io_t *, int, const void *, size_t);
    phase_t phase;
    uint16_t *shadow;
    const uint8_t *src;
    lv_area_t area, band;
    unsigned command, bands, offset, packed, frame_pixels, tx_us;
    bool verify, compare, bad;
} run_t;
static run_t r;

static esp_err_t check_param(esp_lcd_panel_io_t *io, int cmd, const void *data, size_t bytes)
{
    if (cmd == LCD_CMD_CASET || cmd == LCD_CMD_RASET) {
        const uint8_t *p = data;
        bool col = cmd == LCD_CMD_CASET;
        if (!p || bytes != 4 || r.command != (col ? 0u : 1u)) r.bad = true;
        else {
            int lo = p[0] * 256 + p[1], hi = p[2] * 256 + p[3];
            if (col) {
                if (lo != r.area.x1 || hi != r.area.x2) r.bad = true;
            } else {
                int h = lv_area_get_height(&r.area);
                int rows = r.phase.rows ? (int)r.phase.rows : h;
                int n = (h + rows - 1) / rows;
                int idx = r.phase.bottom ? n - 1 - (int)r.bands : (int)r.bands;
                int y = r.area.y1 + idx * rows;
                int end = y + rows - 1;
                if (end > r.area.y2) end = r.area.y2;
                if (idx < 0 || idx >= n || lo != y || hi != end) r.bad = true;
                r.band = r.area;
                r.band.y1 = lo;
                r.band.y2 = hi;
            }
            ++r.command;
        }
    } else if (cmd == LCD_CMD_RAMWR) {
        if (r.command != 2 || bytes) r.bad = true;
        r.command = 3;
        r.offset = 0;
        ++r.bands;
    } else if (cmd != -1) r.bad = true;
    return r.param(io, cmd, data, bytes);
}

static esp_err_t check_color(esp_lcd_panel_io_t *io, int cmd, const void *data, size_t bytes)
{
    size_t n = bytes / 2;
    if (!data || !n || bytes % 2 || cmd != -1 || r.command != 3) r.bad = true;
    if (!r.bad) {
        size_t capacity = lv_area_get_size(&r.band);
        if (n > capacity - r.offset) r.bad = true;
        else {
            size_t at = (size_t)(r.band.y1 - r.area.y1) * lv_area_get_width(&r.area) + r.offset;
            if (memcmp(data, r.src + at * 2, bytes)) r.bad = true;
            r.packed += n;
            r.offset += n;
            if (r.offset == capacity) r.command = 0;
        }
    }
    return r.color(io, cmd, data, bytes);
}

static void observe_flush(lv_display_t *d, const lv_area_t *a, uint8_t *pixels)
{
    int64_t start = esp_timer_get_time();
    if (r.verify) {
        r.area = *a;
        r.src = pixels;
        r.command = r.bands = r.packed = 0;
        if (a->x1 < 0 || a->y1 < 0 || a->x2 >= W || a->y2 >= H) r.bad = true;
        for (int y = a->y1; !r.bad && y <= a->y2; ++y) {
            size_t bytes = lv_area_get_width(a) * 2;
            uint16_t *dest = &r.shadow[y * W + a->x1];
            const uint8_t *row = pixels + (y - a->y1) * bytes;
            if (!r.compare) memcpy(dest, row, bytes);
            else if (memcmp(dest, row, bytes)) r.bad = true;
        }
    }
    r.flush(d, a, pixels);
    r.tx_us += (uint32_t)(esp_timer_get_time() - start);
    r.frame_pixels += lv_area_get_size(a);
    if (r.verify && (r.command || r.packed != lv_area_get_size(a))) r.bad = true;
}

/* 调用方持有 LVGL 锁，期间禁止其他任务提交面板事务。 */
static uint32_t refresh(bool verify, bool compare)
{
    r.verify = verify;
    r.compare = compare;
    r.tx_us = r.frame_pixels = 0;
    if (verify) {
        r.param = r.io->tx_param;
        r.color = r.io->tx_color;
        r.io->tx_param = check_param;
        r.io->tx_color = check_color;
    }
    r.flush = lv_display_get_flush_cb(r.display);
    lv_display_set_flush_cb(r.display, observe_flush);
    int64_t start = esp_timer_get_time();
    lv_refr_now(r.display);
    uint32_t elapsed = (uint32_t)(esp_timer_get_time() - start);
    lv_display_set_flush_cb(r.display, r.flush);
    if (verify) {
        r.io->tx_param = r.param;
        r.io->tx_color = r.color;
    }
    return elapsed;
}

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t rgb)
{
    lv_obj_t *o = lv_obj_create(parent);
    if (!o) return NULL;
    lv_obj_remove_style_all(o);
    lv_obj_set_scrollable(o, false);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(rgb), 0);
    lv_obj_set_size(o, w, h);
    lv_obj_set_pos(o, x, y);
    return o;
}

static bool scene(void)
{
    r.overlay = box(lv_layer_top(), 0, 0, W, H, 0x182631);
    if (!r.overlay) return false;
    for (int i = 0; i < 10; ++i) {
        if (!box(r.overlay, 7 + i * 3, 32 + i * 21, 301 - i * 5, 11,
                 i % 2 ? 0x3188a4 : 0xd49250)) return false;
    }
    r.label = lv_label_create(r.overlay);
    if (!r.label) return false;
    lv_obj_set_style_text_color(r.label, lv_color_white(), 0);
    lv_obj_set_pos(r.label, 5, 5);
    r.marker = box(r.overlay, 0, 48, 47, 69, 0xf5f0ce);
    return r.marker != NULL;
}

static int compare_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static uint32_t p95(uint32_t *values, size_t count)
{
    qsort(values, count, sizeof(*values), compare_u32);
    return values[(95 * count + 99) / 100 - 1];
}

static bool stage(phase_t phase, unsigned round, unsigned seq, uint32_t *score)
{
    uint32_t end[N], send[N], compose[N], gaps[N - 1];
    uint32_t pixels = 0;
    r.phase = phase;
    lvgl_port_lock(0);
    uint32_t failures = periph_lcd_get_stats().failures;
    bool ok = szpi_lcd_screen_load_config(phase.rows, phase.bottom, phase.full_slot) == ESP_OK;
    lv_label_set_text_fmt(r.label, "R%u.%02u  %s", round, seq, phase.label);
    lv_obj_set_pos(r.marker, 0, 48);
    lv_obj_invalidate(r.overlay);
    refresh(true, false);
    ok &= r.frame_pixels == W * H;
    lv_obj_set_pos(r.marker, 29, 71);
    lv_obj_update_layout(r.overlay);
    refresh(true, false);
    ok &= r.frame_pixels > 0 && r.frame_pixels < W * H;
    lv_obj_invalidate(r.overlay);
    refresh(true, true);
    ok &= !r.bad && r.frame_pixels == W * H;
    lvgl_port_unlock();
    vTaskDelay(pdMS_TO_TICKS(450));

    int64_t last_end = 0;
    for (unsigned i = 0; ok && i < N; ++i) {
        lvgl_port_lock(0);
        int64_t start = esp_timer_get_time();
        unsigned step = i < N/2 ? i : N - 1 - i;
        lv_obj_set_pos(r.marker, 4 + step * 17, 42 + (i % 9) * 12);
        if (!phase.local) lv_obj_invalidate(r.overlay);
        refresh(false, false);
        int64_t now = esp_timer_get_time();
        end[i] = (uint32_t)(now - start);
        send[i] = r.tx_us;
        compose[i] = end[i] - send[i];
        if (i) gaps[i-1] = (uint32_t)(now - last_end);
        last_end = now;
        pixels += r.frame_pixels;
        ok = r.frame_pixels && periph_lcd_get_stats().failures == failures;
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    if (!ok) {
        ESP_LOGE(TAG, "round=%u seq=%u %s failed wire_bad=%d pixels=%u", round, seq, phase.label,
                 r.bad, r.frame_pixels);
        return false;
    }
    *score = p95(end, N);
    ESP_LOGI(TAG, "round=%u seq=%u %s rows=%u bottom=%d slot5120=%d local=%d frames=%u pixels=%u"
             " end_p95_us=%u compose_p95_us=%u transfer_p95_us=%u gap_p95_us=%u",
             round, seq, phase.label, phase.rows, phase.bottom, phase.full_slot, phase.local, N,
             (unsigned)pixels, (unsigned)*score, (unsigned)p95(compose,N), (unsigned)p95(send,N),
             (unsigned)p95(gaps,N-1));
    return true;
}

static void run_screen_check(void)
{
    memset(&r, 0, sizeof(r));
    size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t before_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    r.shadow = heap_caps_malloc(W * H * sizeof(*r.shadow), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    lvgl_port_lock(0);
    r.display = periph_lcd_get_disp();
    bool ok = r.shadow && r.display && lv_display_get_horizontal_resolution(r.display) == W &&
              lv_display_get_vertical_resolution(r.display) == H &&
              lv_display_get_color_format(r.display) == LV_COLOR_FORMAT_RGB565 &&
              lv_display_get_flush_cb(r.display) && drv_st7789_get_io_handle(&r.io) == ESP_OK && scene();
    lvgl_port_unlock();
    const phase_t daily = {"Daily window", 0, false, false, false};
    const phase_t dirs[] = {{"Top to bottom",8,false,false,false},{"Bottom to top",8,true,false,false}};
    const unsigned abba[] = {0,1,1,0};
    uint32_t scores[2][2] = {{0}};
    for (unsigned i = 0; ok && i < 4; ++i) {
        svc_power_wake();
        ok = stage(dirs[abba[i]], 1, i+1, &scores[abba[i]][i/2]);
    }
    bool bottom = scores[1][0] < scores[0][0] && scores[1][1] < scores[0][1];
    phase_t wide = {bottom ? "Up 32 rows" : "Down one window", bottom ? 32u : 0u, bottom, false, false};
    phase_t phases[] = {daily, dirs[bottom], wide, wide, wide};
    phases[3].label = "Wide / 5120B";
    phases[3].full_slot = true;
    phases[4] = phases[3];
    phases[4].label = "Wide / local redraw";
    phases[4].local = true;
    uint32_t times[2][5] = {{0}};
    for (unsigned i = 0; ok && i < 10; ++i) {
        unsigned k = i < 5 ? i : 9 - i;
        svc_power_wake();
        ok = stage(phases[k], 2, i+1, &times[i/5][k]);
    }
    unsigned best = 0;
    /* 实际 UI 已按失效区域刷新；色块移动仅核对局部刷新，不参与送屏配置排名。 */
    for (unsigned k = 1; ok && k < 4; ++k) {
        if (times[0][k] * 100ULL < times[0][best] * 95ULL &&
            times[1][k] * 100ULL < times[1][best] * 95ULL) best = k;
    }
    lvgl_port_lock(0);
    szpi_lcd_screen_load_config(0, false, false);
    if (r.overlay) lv_obj_delete(r.overlay);
    if (r.display) lv_refr_now(r.display);
    lvgl_port_unlock();
    free(r.shadow);
    ESP_LOGI(TAG, "complete pass=%d direction=%s measured=%s local_scope=marker_only restored=daily internal_before=%u internal_after=%u"
             " psram_before=%u psram_after=%u",
             ok, dirs[bottom].label, phases[best].label, (unsigned)before,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT), (unsigned)before_psram,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void screen_worker(void *done)
{
    run_screen_check();
    xSemaphoreGive((SemaphoreHandle_t)done);
    vTaskSuspend(NULL);
}

void screen_load_check(void)
{
    enum { DRAW_STACK_BYTES = 16 * 1024 };
    if (uxTaskGetStackHighWaterMark(NULL) >= DRAW_STACK_BYTES) {
        run_screen_check();
        return;
    }
    StaticSemaphore_t storage;
    SemaphoreHandle_t done = xSemaphoreCreateBinaryStatic(&storage);
    TaskHandle_t worker = NULL;
    /* 同核退出：发出完成信号后，调度回调用者再释放任务和 PSRAM 栈。 */
    if (xTaskCreatePinnedToCoreWithCaps(screen_worker, "screen_load", DRAW_STACK_BYTES, done,
                                       uxTaskPriorityGet(NULL), &worker, xPortGetCoreID(),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "complete pass=0 worker allocation failed");
    } else {
        xSemaphoreTake(done, portMAX_DELAY);
        vTaskDeleteWithCaps(worker);
    }
    vSemaphoreDelete(done);
}
