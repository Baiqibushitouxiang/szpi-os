/* Bench-only build: run once after Home is ready. Times include App lifecycle
 * and LVGL submission, up to but excluding the panel's final scan-out. */
#include "fw_app_mgr.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "drv_common.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "svc_power.h"
#include "periph_lcd.h"
#include "periph_touch.h"
#ifdef SZPI_BOARD_ENDURANCE
#include "board_endurance.h"
#endif
#include "nvs.h"
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static int64_t start_us;
static int64_t last_large_us;
static unsigned frame_pixels;
static unsigned large_frames;
static unsigned large_pixels;
static esp_lcd_panel_io_handle_t panel_io;
static bool measure_swipe;
static int64_t first_flush_us;
static int64_t max_send_us;
static int64_t max_compose_us;
static int64_t refresh_us;
static unsigned min_render_stack = UINT32_MAX;
static int64_t last_sample_us;
static int64_t max_input_us;
static lv_indev_data_t pointer;

static void read_pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->state = pointer.state;
    data->point = pointer.point;
}

/* 定时向 LVGL 指针层送入触摸样本，经过与手指相同的命中、拖动和吸附处理。 */
static int64_t drag_page(lv_indev_t *indev, bool next)
{
    int64_t released_us = 0;
    for (int i = 0; i <= 8; i++) {
        lvgl_port_lock(0);
        pointer.state = i < 8 ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        int x = 270 - 32 * (i < 8 ? i : 7);
        pointer.point.x = next ? x : 319 - x;
        pointer.point.y = 108;
        if (i == 8) released_us = esp_timer_get_time();
        lv_indev_read(indev);
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(24));
    }
    return released_us;
}

static void refresh_event(lv_event_t *event)
{
    if (lv_event_get_code(event) == LV_EVENT_REFR_START) {
        int64_t sample = periph_touch_consumed_us();
        if (sample && sample != last_sample_us) {
            last_sample_us = sample;
            int64_t elapsed = esp_timer_get_time() - sample;
            if (elapsed > max_input_us) max_input_us = elapsed;
        }
    }
    if (!start_us) return;
    switch (lv_event_get_code(event)) {
    case LV_EVENT_REFR_START:
        frame_pixels = 0;
        first_flush_us = 0;
        refresh_us = esp_timer_get_time();
        break;
    case LV_EVENT_FLUSH_START: {
        const lv_area_t *area = lv_event_get_param(event);
        if (!frame_pixels) first_flush_us = esp_timer_get_time();
        frame_pixels += lv_area_get_size(area);
        break;
    }
    case LV_EVENT_REFR_READY:
        if (frame_pixels) {
            unsigned stack = uxTaskGetStackHighWaterMark(NULL);
            if (stack < min_render_stack) min_render_stack = stack;
        }
        if (frame_pixels >= 320 * 240 / 2) {
            if (measure_swipe) {
                /* 等最后一笔 SPI 事务完成；面板内部扫描仍需光学测量。 */
                ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(panel_io, -1, NULL, 0));
                int64_t send_us = esp_timer_get_time() - first_flush_us;
                int64_t compose_us = first_flush_us - refresh_us;
                if (send_us > max_send_us) max_send_us = send_us;
                if (compose_us > max_compose_us) max_compose_us = compose_us;
            }
            large_frames++;
            large_pixels += frame_pixels;
            last_large_us = esp_timer_get_time() - start_us;
        }
        break;
    default:
        break;
    }
}

void ui_switch_bench(void)
{
    nvs_handle_t state;
    bool have_state = nvs_open("ui_bench", NVS_READWRITE, &state) == ESP_OK;
    const uint8_t *image = esp_app_get_description()->app_elf_sha256;
    uint8_t saved[32];
    size_t size = sizeof(saved);
    if (have_state && nvs_get_blob(state, "passed", saved, &size) == ESP_OK &&
        size == sizeof(saved) && memcmp(saved, image, size) == 0) {
        nvs_close(state);
        ESP_LOGI("ui.bench", "already passed this image");
        return;
    }
    bool passed = true;
#ifdef SZPI_BOARD_ENDURANCE
    /* 长测只对每个测试镜像自动启动一次，现场复位后应能回到桌面。 */
    size = sizeof(saved);
    if (have_state && nvs_get_blob(state, "attempt", saved, &size) == ESP_OK &&
        size == sizeof(saved) && memcmp(saved, image, size) == 0) {
        nvs_close(state);
        ESP_LOGW("ui.bench", "previous qualification incomplete; desktop available");
        return;
    }
    if (!have_state || nvs_set_blob(state, "attempt", image, sizeof(saved)) != ESP_OK ||
        nvs_commit(state) != ESP_OK) {
        if (have_state) nvs_close(state);
        ESP_LOGE("ui.bench", "cannot persist test state");
        return;
    }
    if (!board_endurance()) {
        nvs_close(state);
        ESP_LOGE("ui.bench", "complete passed=0 (endurance)");
        return;
    }
#endif
    vTaskDelay(pdMS_TO_TICKS(1000));
    lvgl_port_lock(0);
    lv_display_t *disp = lv_display_get_default();
    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(indev, disp);
    lv_indev_set_mode(indev, LV_INDEV_MODE_EVENT);
    lv_indev_set_read_cb(indev, read_pointer);
    ESP_ERROR_CHECK(drv_st7789_get_io_handle(&panel_io));
    lv_display_add_event_cb(disp, refresh_event, LV_EVENT_REFR_START, NULL);
    lv_display_add_event_cb(disp, refresh_event, LV_EVENT_FLUSH_START, NULL);
    lv_display_add_event_cb(disp, refresh_event, LV_EVENT_REFR_READY, NULL);
    lvgl_port_unlock();
    for (int i = 0; i < 60; i++) {
        lvgl_port_lock(0);
        last_large_us = 0;
        frame_pixels = large_frames = large_pixels = 0;
        start_us = esp_timer_get_time();
        esp_err_t err = i % 2 ? fw_app_mgr_back_to_home() : fw_app_mgr_launch("About");
        lvgl_port_unlock();
        vTaskDelay(pdMS_TO_TICKS(400));
        lvgl_port_lock(0);
        start_us = 0;
        if (err != ESP_OK || !large_frames) passed = false;
        ESP_LOGI("ui.bench", "%s round=%d err=%s large_frames=%u pixels=%u last_us=%lld",
                 i % 2 ? "home" : "about", i / 2, esp_err_to_name(err),
                 large_frames, large_pixels, (long long)last_large_us);
        lvgl_port_unlock();
    }
    /* 走桌面真实 tileview 的滚动与吸附绘制路径，覆盖三页和两个方向。 */
    static const int pages[] = {1, 2, 1, 0};
    for (int i = 0; i < 200; i++) {
        if (i % 10 == 0) {
            svc_power_sleep();
            vTaskDelay(pdMS_TO_TICKS(200));
            svc_power_wake();
        }
        lvgl_port_lock(0);
        lv_obj_t *tv = lv_obj_get_child_by_type(lv_screen_active(), 0, &lv_tileview_class);
        if (!tv) {
            lvgl_port_unlock();
            ESP_LOGE("ui.bench", "desktop not active");
            passed = false;
            break;
        }
        int target = pages[i % 4];
        max_send_us = max_compose_us = last_large_us = 0;
        frame_pixels = large_frames = large_pixels = 0;
        measure_swipe = true;
        start_us = esp_timer_get_time();
        bool drag = i >= 100;
        if (!drag) lv_tileview_set_tile_by_index(tv, target, 0, LV_ANIM_ON);
        lvgl_port_unlock();
        int64_t release_us = drag ? drag_page(indev, i % 4 < 2) : 0;
        vTaskDelay(pdMS_TO_TICKS(550));
        lvgl_port_lock(0);
        int64_t after_release = drag ? start_us + last_large_us - release_us : 0;
        start_us = 0;
        measure_swipe = false;
        tv = lv_obj_get_child_by_type(lv_screen_active(), 0, &lv_tileview_class);
        bool reached = tv && lv_obj_get_scroll_x(tv) == target * lv_obj_get_content_width(tv);
        if (!reached || !large_frames) passed = false;
        ESP_LOGI("ui.bench", "swipe=%d target=%d reached=%d frames=%u draw_max_us=%lld send_max_us=%lld settled_us=%lld release_us=%lld dma_largest=%u",
                 i, target, reached, large_frames, (long long)max_compose_us, (long long)max_send_us,
                 (long long)last_large_us, (long long)after_release,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        lvgl_port_unlock();
    }
    lvgl_port_lock(0);
    periph_lcd_stats_t lcd = periph_lcd_get_stats();
    passed = passed && lcd.failures == 0;
    ESP_LOGI("ui.bench", "lcd_errors=%u max_copy_us=%u max_spi_us=%u physical_sample_to_draw_max_us=%lld",
             (unsigned)lcd.failures, (unsigned)lcd.max_copy_us, (unsigned)lcd.max_spi_us,
             (long long)max_input_us);
    lv_indev_delete(indev);
    lv_display_remove_event_cb_with_user_data(disp, refresh_event, NULL);
    lvgl_port_unlock();
    esp_err_t app_err = fw_app_mgr_launch("ChessClock");
    vTaskDelay(pdMS_TO_TICKS(400));
    bool clock_ok = app_err == ESP_OK && fw_app_mgr_is_foreground("ChessClock");
    fw_app_mgr_back_to_home();
    passed = passed && clock_ok && fw_app_mgr_is_foreground(FW_APP_HOME_NAME);
    ESP_LOGI("ui.bench", "chess clock open/back=%d", clock_ok && fw_app_mgr_is_foreground(FW_APP_HOME_NAME));
    if (have_state) {
        if (passed && nvs_set_blob(state, "passed", image, sizeof(saved)) == ESP_OK) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(nvs_commit(state));
        }
        nvs_close(state);
    }
    ESP_LOGI("ui.bench", "complete passed=%d render_stack_min=%u", passed, min_render_stack);
}
