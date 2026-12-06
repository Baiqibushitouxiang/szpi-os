/* SPDX-FileCopyrightText: 2026 SZPI-OS
 * 只链接到诊断镜像，由独立任务在桌面稳定后调用一次。运行期间保持 TF 卡、包文件
 * 和前台不变，不触摸控件。两组使用同一个已安装入口，校验与日志不计入启动时间。
 */
#include "fw_app_mgr.h"
#include "fw_script.h"
#include "periph_lcd.h"
#include "svc_power.h"
#include "szapp.h"
#include "szapp_bundled.h"
#include "szapp_paths.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "check.hotpath";
enum { PACKAGES = 10, FRAME_MS = 3000, EXIT_MS = 2000, DMA_MIN = 4096, INTERNAL_MIN = 8192 };

/* 固定的首屏标题或控件，不依赖卡上已有的用户数据。 */
static const struct { const char *id, *label; } screens[] = {
    {"pantry", "新增"}, {"splitbill", "加成员"}, {"flashcards", "选组"}, {"resistor", "首位"},
    {"nonogram", "1/5"}, {"packing", "行李清单"}, {"habit", "习惯打卡"},
    {"loanbook", "物品借还簿"}, {"mastermind", "密码破译"}, {"tournament", "循环赛记分台"},
};
_Static_assert(sizeof(screens) / sizeof(screens[0]) == PACKAGES, "screen count");

typedef struct {
    size_t dma, internal;
} blocks_t;

static blocks_t largest_blocks(void)
{
    return (blocks_t){
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
    };
}

static bool enough(blocks_t b)
{
    return b.dma >= DMA_MIN && b.internal >= INTERNAL_MIN;
}

static bool has_label(lv_obj_t *obj, const char *label)
{
    if (lv_obj_check_type(obj, &lv_label_class) && !strcmp(lv_label_get_text(obj), label))
        return lv_obj_is_visible(obj);
    uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n; ++i) {
        if (has_label(lv_obj_get_child(obj, i), label)) return true;
    }
    return false;
}

typedef struct {
    lv_display_t *display;
    lv_obj_t *home;
    const char *label;
    bool returning;
    int64_t app_frame, home_frame;
} frames_t;

/* LVGL 锁内读取和更新。只认真实刷新，排除桌面浮层、脚本日志页及其他包页。 */
static void flushed(lv_event_t *event)
{
    frames_t *f = lv_event_get_user_data(event);
    if (!lv_display_flush_is_last(f->display)) return;
    lv_obj_t *screen = lv_display_get_screen_active(f->display);
    int64_t now = esp_timer_get_time();
    if (f->returning) {
        if (!f->home_frame && screen == f->home && fw_app_mgr_is_foreground(FW_APP_HOME_NAME))
            f->home_frame = now;
    } else if (!f->app_frame && screen && screen != f->home && fw_script_owns_screen() &&
               has_label(screen, f->label)) {
        f->app_frame = now;
    }
}

static bool idle_at_home(lv_obj_t *home)
{
    return home && lv_screen_active() == home && fw_app_mgr_is_foreground(FW_APP_HOME_NAME) &&
           !fw_script_owns_screen() && !fw_script_is_running() && !xTaskGetHandle("script_task");
}

static bool check_run(size_t index, lv_obj_t *home, const char *label, bool package, long *first_ms)
{
    const char *id = szapp_bundle_id(index);
    const char *route = package ? "package" : "path";
    char source[96], entry[96];
    snprintf(source, sizeof(source), SZAPP_PACKAGES "/%s.szapp", id);
    snprintf(entry, sizeof(entry), SZAPP_APPS "/%s/main.lua", id);
    bool source_ok = szapp_bundle_matches(index, source);
    bool entry_ok = szapp_bundle_matches(index, entry);
    if (!source_ok || !entry_ok) {
        ESP_LOGE(TAG, "app=%s route=%s source=%d entry=%d pass=0", id, route, source_ok, entry_ok);
        return false;
    }

    svc_power_wake();
    lvgl_port_lock(0);
    frames_t f = {.display = lv_display_get_default(), .home = home, .label = label};
    bool armed = idle_at_home(home) && f.display &&
                 lv_display_add_event_cb(f.display, flushed, LV_EVENT_FLUSH_FINISH, &f);
    uint32_t errors = periph_lcd_get_stats().failures;
    lvgl_port_unlock();
    if (!armed) {
        ESP_LOGE(TAG, "app=%s route=%s could not arm on idle Home pass=0", id, route);
        return false;
    }

    blocks_t before = largest_blocks(), active = {0};
    int64_t start = esp_timer_get_time();
    esp_err_t launch = package ? szapp_launch(id) : fw_script_run(entry);
    bool ready = false, returned = false;
    esp_err_t stop = ESP_ERR_INVALID_STATE;
    int64_t exit_us = -1;
    if (launch == ESP_OK) {
        do {
            lvgl_port_lock(0);
            ready = f.app_frame && fw_script_is_running() && fw_script_owns_screen();
            lvgl_port_unlock();
            if (ready || !xTaskGetHandle("script_task")) break;
            vTaskDelay(1);
        } while (esp_timer_get_time() - start <= FRAME_MS * 1000);
        if (ready) active = largest_blocks();

        lvgl_port_lock(0);
        f.returning = true;
        int64_t stop_start = esp_timer_get_time();
        lvgl_port_unlock();
        stop = fw_script_stop();
        do {
            lvgl_port_lock(0);
            returned = f.home_frame && idle_at_home(home);
            lvgl_port_unlock();
            if (returned) {
                exit_us = esp_timer_get_time() - stop_start;
                break;
            }
            vTaskDelay(1);
        } while (esp_timer_get_time() - stop_start <= EXIT_MS * 1000);
    }
    lvgl_port_lock(0);
    lv_display_remove_event_cb_with_user_data(f.display, flushed, &f);
    uint32_t lcd_errors = periph_lcd_get_stats().failures - errors;
    lvgl_port_unlock();
    blocks_t after = largest_blocks();
    int64_t first_us = f.app_frame ? f.app_frame - start : -1;
    *first_ms = first_us < 0 ? -1 : (long)((first_us + 999) / 1000);
    long exit_ms = exit_us < 0 ? -1 : (long)((exit_us + 999) / 1000);
    bool pass = ready && first_us >= 0 && first_us <= FRAME_MS * 1000 && stop == ESP_OK &&
                returned && exit_us <= EXIT_MS * 1000 && !lcd_errors &&
                enough(before) && enough(active) && enough(after);
    ESP_LOGI(TAG, "app=%s route=%s launch=%s first_ms=%ld stop=%s exit_ms=%ld home_idle=%d "
             "lcd_errors=%lu dma=%zu/%zu/%zu internal=%zu/%zu/%zu pass=%d",
             id, route, esp_err_to_name(launch), *first_ms, esp_err_to_name(stop), exit_ms,
             returned, (unsigned long)lcd_errors, before.dma, active.dma, after.dma,
             before.internal, active.internal, after.internal, pass);
    return pass;
}

void hotpath_check(void)
{
    ESP_LOGI(TAG, "limits first_ms<=%d exit_ms<=%d dma_bytes>=%d internal_bytes>=%d lcd_errors=0",
             FRAME_MS, EXIT_MS, DMA_MIN, INTERNAL_MIN);
    lvgl_port_lock(0);
    lv_obj_t *home = lv_display_get_default() ? lv_screen_active() : NULL;
    bool idle = idle_at_home(home);
    lvgl_port_unlock();
    size_t count = szapp_bundle_count();
    if (!idle || count != PACKAGES) {
        ESP_LOGE(TAG, "complete pairs=0/10 home_idle=%d bundles=%zu pass=0", idle, count);
        return;
    }

    unsigned pairs = 0, runs = 0;
    long sums[2] = {0};
    for (size_t i = 0; i < count; ++i) {
        const char *id = szapp_bundle_id(i);
        /* 清单和内置资源顺序一致，清单变化时先核对对应的界面标记。 */
        if (!id || strcmp(id, screens[i].id)) {
            ESP_LOGE(TAG, "unexpected bundle at index=%zu expected=%s", i, screens[i].id);
            break;
        }
        long ms[2];
        unsigned arm;
        for (arm = 0; arm < 2; ++arm) {
            unsigned package = (i + arm + 1) % 2;
            if (!check_run(i, home, screens[i].label, package, &ms[package])) break;
            ++runs;
        }
        if (arm != 2) break;
        ++pairs;
        sums[0] += ms[0];
        sums[1] += ms[1];
        ESP_LOGI(TAG, "pair=%s package_ms=%ld path_ms=%ld package_minus_path_ms=%ld",
                 id, ms[1], ms[0], ms[1] - ms[0]);
    }
    if (pairs == PACKAGES)
        ESP_LOGI(TAG, "paired_mean package_ms=%ld path_ms=%ld", sums[1] / PACKAGES, sums[0] / PACKAGES);
    ESP_LOGI(TAG, "complete pairs=%u/10 runs=%u/20 pass=%d", pairs, runs, pairs == PACKAGES);
}
