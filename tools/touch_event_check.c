/* 板上触摸诊断。只在诊断镜像中链接。 */
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "fw_app_mgr.h"
#include "fw_asset.h"
#include "periph_lcd.h"
#include "periph_touch.h"
#include <inttypes.h>
#include <stdlib.h>

static const char *TAG = "check.touch";
enum { OBSERVE_SECONDS = 20, DOT_SIZE = 18, LAST_MS = 255 };

/* 以 1 ms 向上取整。最后一个桶单列超量程值，不能当成 255 ms。 */
typedef struct {
    unsigned count;
    unsigned bins[LAST_MS + 2];
} latency_t;

typedef struct {
    lv_display_t *display;
    lv_obj_t *cover, *dot, *label;
    lv_indev_t *physical, *probe;
    lv_indev_data_t test_input;
    unsigned test_down, test_up, test_move, test_click;
    int width, height, dot_x, dot_y;
    int64_t start, end, pending_draw, drawn, last_sample;
    unsigned down, moves, up, frame_errors;
    uint32_t frame_failures;
    latency_t press, draw, flush;
} check_t;

static void record(latency_t *h, int64_t us)
{
    unsigned ms = (unsigned)((us + 999) / 1000);
    ++h->bins[ms > LAST_MS ? LAST_MS + 1 : ms];
    ++h->count;
}

static void report(const char *name, const latency_t *h)
{
    if (!h->count) {
        ESP_LOGI(TAG, "%s n=0 p95_ms=NA", name);
        return;
    }
    unsigned rank = (95 * h->count + 99) / 100;
    for (unsigned i = 0; i <= LAST_MS; ++i) {
        if (rank <= h->bins[i]) {
            ESP_LOGI(TAG, "%s n=%u p95_ms_ceil=%u", name, h->count, i);
            return;
        }
        rank -= h->bins[i];
    }
    ESP_LOGI(TAG, "%s n=%u p95_ms=>%u", name, h->count, LAST_MS);
}

static int dot_origin(int center, int extent)
{
    int pos = center - DOT_SIZE / 2;
    if (pos < 0) return 0;
    return pos > extent - DOT_SIZE ? extent - DOT_SIZE : pos;
}

static void pointer_event(lv_event_t *e)
{
    check_t *c = lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING &&
        code != LV_EVENT_RELEASED && code != LV_EVENT_SHORT_CLICKED) return;
    lv_indev_t *dev = lv_event_get_indev(e);
    bool auto_test = c->probe && dev == c->probe;
    if (code == LV_EVENT_SHORT_CLICKED) {
        if (auto_test) ++c->test_click;
        return;
    }
    int64_t now = esp_timer_get_time();
    if (!auto_test && (dev != c->physical || !c->start || now >= c->end)) return;
    if (code == LV_EVENT_RELEASED) {
        if (auto_test) ++c->test_up;
        else ++c->up;
        return;
    }

    lv_point_t p;
    lv_indev_get_point(dev, &p);
    int x = dot_origin(p.x, c->width);
    int y = dot_origin(p.y, c->height);
    bool moved = x != c->dot_x || y != c->dot_y;
    if (auto_test) {
        if (code == LV_EVENT_PRESSED) ++c->test_down;
        else if (moved) ++c->test_move;
    } else {
        int64_t sample = periph_touch_consumed_us();
        if (sample < c->start || sample > now) return;
        if (code == LV_EVENT_PRESSED) {
            ++c->down;
            record(&c->press, now - sample);
        } else if (moved) {
            ++c->moves;
        }
        if (sample != c->last_sample && (moved || code == LV_EVENT_PRESSED)) {
            c->pending_draw = sample;
            c->last_sample = sample;
            lv_obj_invalidate(c->dot);
        }
    }
    if (moved) {
        c->dot_x = x;
        c->dot_y = y;
        lv_obj_set_pos(c->dot, x, y);
    }
}

static void dot_drawn(lv_event_t *e)
{
    check_t *c = lv_event_get_user_data(e);
    if (!c->pending_draw) return;
    c->drawn = c->pending_draw;
    c->pending_draw = 0;
    record(&c->draw, esp_timer_get_time() - c->drawn);
}

static void display_event(lv_event_t *e)
{
    check_t *c = lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_REFR_START) {
        c->drawn = 0;
        c->frame_failures = periph_lcd_get_stats().failures;
    } else if (lv_event_get_code(e) == LV_EVENT_FLUSH_FINISH && c->drawn &&
               lv_display_flush_is_last(c->display)) {
        /* 常规 LCD 刷新回调已等待 SPI 完成。整帧有错误时不能算作送屏成功。 */
        if (periph_lcd_get_stats().failures == c->frame_failures) {
            record(&c->flush, esp_timer_get_time() - c->drawn);
        } else {
            ++c->frame_errors;
        }
        c->drawn = 0;
    }
}

static void probe_read(lv_indev_t *dev, lv_indev_data_t *data)
{
    check_t *c = lv_indev_get_user_data(dev);
    data->point = c->test_input.point;
    data->state = c->test_input.state;
}

static bool probe_step(check_t *c, int x, int y, lv_indev_state_t state)
{
    lv_point_t p = { .x = x, .y = y };
    /* 先确认坐标命中遮罩。自动输入不会落到桌面或状态栏按钮上。 */
    if (lv_indev_search_obj(lv_display_get_layer_sys(c->display), &p) != c->cover) return false;
    c->test_input.point = p;
    c->test_input.state = state;
    lv_indev_read(c->probe);
    lv_obj_update_layout(c->cover);
    return lv_obj_get_x(c->dot) == dot_origin(x, c->width) &&
           lv_obj_get_y(c->dot) == dot_origin(y, c->height);
}

static bool run_probe(check_t *c)
{
    c->probe = lv_indev_create();
    if (!c->probe) return false;
    lv_indev_set_type(c->probe, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(c->probe, c->display);
    lv_indev_set_mode(c->probe, LV_INDEV_MODE_EVENT);
    lv_indev_set_user_data(c->probe, c);
    lv_indev_set_read_cb(c->probe, probe_read);
    int mid = c->height / 2;
    bool ok = probe_step(c, 1, mid, LV_INDEV_STATE_PRESSED) &&
              probe_step(c, c->width - 2, mid, LV_INDEV_STATE_PRESSED) &&
              probe_step(c, c->width / 2, mid, LV_INDEV_STATE_PRESSED) &&
              probe_step(c, c->width / 2, mid, LV_INDEV_STATE_RELEASED) &&
              c->test_down == 1 && c->test_move == 2 && c->test_up == 1;
    unsigned clicks = c->test_click;
    ok = ok && probe_step(c, c->width / 2, mid, LV_INDEV_STATE_PRESSED) &&
         probe_step(c, c->width / 2, mid, LV_INDEV_STATE_RELEASED) &&
         c->test_down == 2 && c->test_up == 2 && c->test_move == 2 && c->test_click == clicks + 1;
    lv_indev_delete(c->probe);
    c->probe = NULL;
    return ok;
}

static bool create_surface(check_t *c)
{
    c->display = periph_lcd_get_disp();
    if (!c->display || !fw_app_mgr_is_foreground(FW_APP_HOME_NAME)) return false;
    /* 板上只有一个物理指针。有其它指针时不能确定样本的来源。 */
    for (lv_indev_t *d = lv_indev_get_next(NULL); d; d = lv_indev_get_next(d)) {
        if (lv_indev_get_display(d) != c->display || lv_indev_get_type(d) != LV_INDEV_TYPE_POINTER) continue;
        if (c->physical || lv_indev_get_state(d) == LV_INDEV_STATE_PRESSED) return false;
        c->physical = d;
    }
    c->width = lv_display_get_horizontal_resolution(c->display);
    c->height = lv_display_get_vertical_resolution(c->display);
    if (!c->physical || c->width < 4 * DOT_SIZE || c->height < 4 * DOT_SIZE) return false;

    c->cover = lv_obj_create(lv_display_get_layer_sys(c->display));
    if (!c->cover) return false;
    lv_obj_remove_style_all(c->cover);
    lv_obj_set_pos(c->cover, 0, 0);
    lv_obj_set_size(c->cover, c->width, c->height);
    lv_obj_set_style_bg_color(c->cover, lv_color_hex(0x182027), 0);
    lv_obj_set_style_bg_opa(c->cover, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(c->cover, false);
    lv_obj_set_clickable(c->cover, true);
    lv_obj_set_press_lock(c->cover, true);
    c->label = lv_label_create(c->cover);
    c->dot = lv_obj_create(c->cover);
    if (!c->label || !c->dot) return false;
    lv_obj_set_clickable(c->label, false);
    lv_obj_set_style_text_font(c->label, fw_asset_font_cn(), 0);
    lv_obj_set_style_text_color(c->label, lv_color_white(), 0);
    lv_label_set_text(c->label, "触摸观察 20 秒 · 请拖动圆点");
    lv_obj_align(c->label, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_remove_style_all(c->dot);
    lv_obj_set_size(c->dot, DOT_SIZE, DOT_SIZE);
    lv_obj_set_clickable(c->dot, false);
    lv_obj_set_scrollable(c->dot, false);
    lv_obj_set_style_radius(c->dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(c->dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(c->dot, lv_color_hex(0xffc44b), 0);
    lv_obj_update_layout(c->cover);
    return lv_obj_add_event_cb(c->cover, pointer_event, LV_EVENT_ALL, c) &&
           lv_obj_add_event_cb(c->dot, dot_drawn, LV_EVENT_DRAW_MAIN_END, c) &&
           lv_display_add_event_cb(c->display, display_event, LV_EVENT_ALL, c);
}

/* 从诊断任务调用；观察期间 LVGL 任务必须能继续派发真实输入。 */
void touch_event_check(void)
{
    static bool running;  /* 由 LVGL 锁保护 */
    check_t *c = calloc(1, sizeof(*c));
    if (!c) {
        ESP_LOGE(TAG, "setup=NO_MEMORY real=NO_SAMPLES improvement=UNASSESSED");
        return;
    }
    lvgl_port_lock(0);
    if (running) {
        lvgl_port_unlock();
        free(c);
        ESP_LOGW(TAG, "already running");
        return;
    }
    running = true;
    bool ready = create_surface(c);
    bool automatic = ready && run_probe(c);
    if (ready) {
        lv_refr_now(c->display);
        c->start = esp_timer_get_time();
        c->end = c->start + OBSERVE_SECONDS * 1000000LL;
    }
    periph_touch_stats_t before = periph_touch_get_stats();
    lvgl_port_unlock();
    ESP_LOGI(TAG, "setup=%d automatic=%s", ready, automatic ? "PASS" : "FAIL");

    if (ready) {
        int64_t left;
        while ((left = c->end - esp_timer_get_time()) > 0) {
            vTaskDelay(pdMS_TO_TICKS((left + 999) / 1000) + 1);
        }
    }

    lvgl_port_lock(0);
    if (ready && c->pending_draw) lv_refr_now(c->display);
    periph_touch_stats_t after = periph_touch_get_stats();
    if (c->cover) {
        if (lv_indev_get_state(c->physical) == LV_INDEV_STATE_PRESSED) {
            lv_indev_wait_release(c->physical);
        }
        lv_display_remove_event_cb_with_user_data(c->display, display_event, c);
        lv_obj_delete(c->cover);
        lv_refr_now(c->display);
    }
    bool home = fw_app_mgr_is_foreground(FW_APP_HOME_NAME);
    running = false;
    lvgl_port_unlock();

    ESP_LOGI(TAG, "real=%s down=%u move=%u up=%u home=%d improvement=UNASSESSED",
             c->down || c->moves ? "OBSERVED" : "NO_SAMPLES", c->down, c->moves, c->up, home);
    ESP_LOGI(TAG, "dispatch=%" PRIu32 " coalesced=%" PRIu32 " wakeups=%" PRIu32
             " cancellations=%" PRIu32 " overflows=%" PRIu32 " frame_errors=%u",
             after.dispatched - before.dispatched, after.coalesced - before.coalesced,
             after.wakeups - before.wakeups, after.cancellations - before.cancellations,
             after.overflows - before.overflows, c->frame_errors);
    report("sample_to_press", &c->press);
    report("sample_to_dot_draw", &c->draw);
    report("sample_to_final_spi", &c->flush);
    free(c);
}
