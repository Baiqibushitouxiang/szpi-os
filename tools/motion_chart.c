/* 数据始终只有竖边；相机和相机时钟保持关闭，发送同样大小、格式的预览区。 */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "svc_camera.h"
#include "svc_power.h"
#include "fw_statusbar.h"
#include "periph_lcd.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include <stdlib.h>
#include <string.h>
extern void szpi_lcd_bench_columns(int dir);
static const char *TAG = "check.motion";
enum { W = 320, H = 240 - FW_STATUSBAR_H };

void camera_present_check(void)
{
    uint16_t *pixels = heap_caps_malloc(W*H*2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pixels || svc_camera_is_open()) {
        free(pixels);
        ESP_LOGE(TAG, "complete pass=0");
        return;
    }
    const lv_image_dsc_t img = {.header={.magic=LV_IMAGE_HEADER_MAGIC,.cf=LV_COLOR_FORMAT_RGB565_SWAPPED,
                                .w=W,.h=H,.stride=2*W},.data=(const uint8_t *)pixels,.data_size=W*H*2};
    memset(pixels, 0, W*H*2);
    lvgl_port_lock(0);
    lv_obj_t *view = lv_image_create(lv_layer_top());
    lv_obj_align(view, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_image_set_src(view, &img);
    lv_obj_t *label = lv_label_create(lv_layer_top());
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 2);
    lv_obj_set_style_bg_color(label, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(label, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    uint32_t errors = periph_lcd_get_stats().failures;
    lvgl_port_unlock();
    static const struct {const char *label; int dx, dir;} phases[] = {
        {"0 STILL",0,0},{"1 MOVE RIGHT",3,0},{"2 MOVE LEFT",-3,0},
        {"3 MOVE RIGHT / LR",3,1},{"4 MOVE RIGHT / RL",3,-1},{"5 STILL",0,0}
    };
    bool ok = true;
    int offset = 0;
    for (unsigned i=0; i<sizeof(phases)/sizeof(phases[0]) && ok; ++i) {
        svc_power_wake();
        lvgl_port_lock(0);
        szpi_lcd_bench_columns(phases[i].dir);
        lv_label_set_text(label, phases[i].label);
        lvgl_port_unlock();
        ESP_LOGI(TAG, "%s camera=off", phases[i].label);
        int64_t start = esp_timer_get_time(), next = start;
        unsigned updates = 0;
        while (esp_timer_get_time()-start < 10000000 && ok) {
            lvgl_port_lock(0);
            offset = (offset+W+phases[i].dx)%W;
            for (unsigned x=0; x<W; ++x) {
                unsigned u = (x+W-offset)%W;
                pixels[x] = u<27 ? 0xffff : (u>=101 && u<133 ? 0xe007 :
                            (u>=223 && u<255 ? 0x00f8 : 0x0000));
            }
            for (unsigned y=1; y<H; ++y) memcpy(pixels+y*W, pixels, W*2);
            lv_image_cache_drop(&img);
            lv_obj_invalidate(view);
            lv_refr_now(lv_display_get_default());
            ok = !svc_camera_is_open() && errors == periph_lcd_get_stats().failures;
            lvgl_port_unlock();
            ++updates;
            next += 43750;
            int64_t left = next - esp_timer_get_time();
            if (left>0) vTaskDelay(pdMS_TO_TICKS((left+999)/1000) ?: 1);
            else next = esp_timer_get_time();
        }
        ESP_LOGI(TAG, "phase=%u updates=%u", i, updates);
    }
    lvgl_port_lock(0);
    szpi_lcd_bench_columns(0);
    lv_obj_delete(label);
    lv_obj_delete(view);
    lv_image_cache_drop(&img);
    lvgl_port_unlock();
    free(pixels);
    ESP_LOGI(TAG, "complete pass=%d", ok);
}
